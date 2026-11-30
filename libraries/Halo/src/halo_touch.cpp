// Halo's own touch driver for the AMOLED-1.8 — CST820 (I2C 0x15, board V2) or FT3168 (0x38, V1) — and everything else
// on the same I2C bus (SDA 15, SCL 14, 400 kHz): the IO expander, the power chip, the battery.
//
// Board (ht_bus_begin, the very first thing — before the display): the TCA9554 expander (0x20) holds the panel reset
// (EXIO0), its power (EXIO1) and the touch reset (EXIO2). As in Waveshare's board_variant.c: EXIO0–2 and EXIO7 (card
// CS, high) are outputs, resets low for 20 ms, then everything high and 150 ms to start up. Then — who answered: touch
// at 0x15 is V2, at 0x38 — V1.
//
// Touch: while a finger is on the screen, the chip pulls the INT line (GPIO21) low for every report (CST820 —
// "periodic" mode 0x40 in register 0xFA, FT3168 — "per report" mode 1 in 0xA4). The interrupt stores the time and
// wakes the reading task (core 0). Both report from register 0x02, 5 bytes: finger count, X (top 4 bits in the low bits
// of the first byte), Y the same. Axes as on the screen, no rotation or mirroring. 0 fingers (or, on the FT3168, a
// "lifted" event) — release at once; 60 ms without reports — likewise.
//
// On the same bus is the AXP2101 power chip (0x34): it reads the PWR button, not the ESP32. Every 100 ms the same task
// reads its interrupt flags (register 0x49: bit 3 — short press, after release; bit 2 — long, ~1.5 s, while held) and
// clears them by writing the same bits back, and asks the motion sensor whether it has seen motion (halo_power.cpp).
// The i2c_master driver has one bus for all the chips and interleaves them itself.
// Every 2 s — the battery: present (0x00, bit 3), USB (0x00 bit 5 and 0x01 bit 3 = 0), charging (0x01, bits 6..5 = 1),
// percent (0xA4 — the chip's "fuel gauge", enabled by bit 3 in 0x18), voltage (0x34/0x35, mV — the ADC is enabled by
// bit 0 in 0x30).
// The power chip's TS pin is not connected to a temperature sensor on this board: its measurement is turned off (as in
// Waveshare's 90_axp2101_pmu example), otherwise charging may not start.
// Not done (a known gap): nothing switches the watch off on a low battery. The firmware only shows the percent; the
// cell is guarded by the AXP2101's own power-off threshold alone, left at its default (register 0x24 = 0: 2.6 V on the
// system rail) — low for a Li-ion cell that is left there.
#include "halo_internal.h"

#include <driver/gpio.h>
#include <driver/i2c_master.h>

static i2c_master_bus_handle_t bus;
static i2c_master_dev_handle_t dev, pmu, exio;
static uint8_t rev, tp_addr;
static SemaphoreHandle_t bus_mx;  // the touch task holds the bus for its transfers, sleep — for as long as it sleeps

void ht_bus_lock() {
  if (bus_mx) xSemaphoreTake(bus_mx, portMAX_DELAY);
}
void ht_bus_unlock() {
  if (bus_mx) xSemaphoreGive(bus_mx);
}
static volatile uint8_t pwr_ev;  // HALO_PWR_* since the last halo_pwr_event()
static uint32_t pmu_at, batt_at;
static HaloBattery batt;
static portMUX_TYPE batt_mux = portMUX_INITIALIZER_UNLOCKED;

static bool reg_write(i2c_master_dev_handle_t d, uint8_t r, uint8_t v);

// The power chip's registers. A read can fail (a glitch on the bus), and its value must not then be taken as 0: 0 put
// back into the rail register (0x80) would switch DCDC1 — the whole board's 3.3 V — off, and a status of 0 reads as
// "no battery, no USB". So a read is tried twice, and whoever asked skips its write, or keeps what it knew
static bool pmu_read(uint8_t r, uint8_t *v) {
  for (int i = 0; i < 2; i++)
    if (i2c_master_transmit_receive(pmu, &r, 1, v, 1, 20) == ESP_OK) return true;
  return false;
}

static bool pmu_update(uint8_t r, uint8_t clear, uint8_t set) {  // these bits off and on, the rest as read
  uint8_t v;
  if (!pmu_read(r, &v)) return LOG("pmu: register 0x%02x did not read — left as it is\n", r), false;
  v = (v & ~clear) | set;
  return reg_write(pmu, r, v) || reg_write(pmu, r, v);
}

static void battery_poll(bool now = false) {
  if (!pmu || (!now && batt.ok && millis() - batt_at < 2000)) return;
  // A read failed — the state stays as it was, and the next look is the task's next round (not 2 s later): 2 s of
  // "no battery, no USB" could put a watch on USB into a real sleep (halo_power.cpp), and its port would be gone
  uint8_t s1, s2, pct = 0, hi = 0, lo = 0;
  if (!pmu_read(0x00, &s1) || !pmu_read(0x01, &s2)) return;
  HaloBattery b;
  b.ok = true, b.present = s1 & 0x08, b.usb = (s1 & 0x20) && !(s2 & 0x08), b.charging = (s2 >> 5) == 1;
  if (b.present && !(pmu_read(0xA4, &pct) && pmu_read(0x34, &hi) && pmu_read(0x35, &lo))) return;
  b.percent = b.present ? (int8_t)min(100, (int)pct) : -1;
  b.mv = b.present ? (uint16_t)((hi & 0x1F) << 8 | lo) : 0;
  portENTER_CRITICAL(&batt_mux);
  batt = b;
  portEXIT_CRITICAL(&batt_mux);
  batt_at = millis();
}

HaloBattery halo_battery() {
  portENTER_CRITICAL(&batt_mux);
  const HaloBattery b = batt;
  portEXIT_CRITICAL(&batt_mux);
  return b;
}

// The sleep (halo_power.cpp), between its short wake-ups: has USB power arrived? The touch task, which reads the power
// chip, does not get to run then. Both status bytes in one read; USB is there — the whole battery state anew, so that
// the frame task sees it at once
bool ht_usb_check() {
  if (!pmu) return false;
  uint8_t r = 0x00, s[2] = {};
  ht_bus_lock();
  const bool usb = i2c_master_transmit_receive(pmu, &r, 1, s, 2, 20) == ESP_OK && (s[0] & 0x20) && !(s[1] & 0x08);
  if (usb) battery_poll(true);
  ht_bus_unlock();
  // USB only if the frame task will see it too: with the battery state not stored (a read failed), "USB arrived" woke
  // the board, the next frame found no USB and it went straight back to sleep
  return usb && halo_battery().usb;
}
static TaskHandle_t task;
static DRAM_ATTR volatile uint32_t irq_us;

#define HIST 8
static HaloTouchSample hist[HIST];
static int hist_n, hist_head;
static portMUX_TYPE hist_mux = portMUX_INITIALIZER_UNLOCKED;

int halo_touch_samples(HaloTouchSample *out, int max) {
  portENTER_CRITICAL(&hist_mux);
  const int n = min(max, hist_n);
  for (int i = 0; i < n; i++) out[i] = hist[(hist_head - i + HIST) % HIST];
  portEXIT_CRITICAL(&hist_mux);
  return n;
}

static void IRAM_ATTR tp_isr(void *) {
  irq_us = (uint32_t)esp_timer_get_time();
  if (halo_trace_on) halo_trace_put(TR_TOUCH, irq_us, 0, 0);
  BaseType_t woken = pdFALSE;
  if (task) vTaskNotifyGiveFromISR(task, &woken);
  if (woken) portYIELD_FROM_ISR();
}

// For the log: where it touched down and lifted, how many reports
static int16_t down_x, down_y, last_x, last_y;
static uint16_t reports;
static volatile uint32_t downs;  // touches so far (their first reports): the waking touch is told from a later one

uint32_t ht_touch_downs() {
  return downs;
}

static void release(const char *why) {
  portENTER_CRITICAL(&hist_mux);
  hist_n = 0;
  portEXIT_CRITICAL(&hist_mux);
  if (reports) LOG("touch up %d,%d: moved %+d,%+d, %u reports (%s)\n", last_x, last_y, last_x - down_x, last_y - down_y,
                   reports, why);
  reports = 0;
}

// PWR button: the power chip's flags — every 100 ms (from the touch task: it wakes up at least every 60 ms). A press
// while the board sleeps does not count (PWR does not wake it): the chip keeps the flag, and the first read after a
// wake-up — up to a minute later — would lock a watch that has only just been woken. Flags read while asleep
// ("pretending", halo_asleep) are dropped, and those latched in a real sleep are cleared at the wake-up itself
// (ht_pwr_drop, from the frame task). It used to arm a flag for the first poll after the wake instead — and a real
// press in the up to 170 ms before that poll (behind the touch chip's reset) was dropped with them
void ht_pwr_drop() {
  uint8_t st;
  if (!pmu) return;
  ht_bus_lock();
  if (pmu_read(0x49, &st) && (st &= 0x0C)) reg_write(pmu, 0x49, st), LOG("pwr: pressed while asleep — ignored\n");
  ht_bus_unlock();
}

static void pmu_poll() {
  if (!pmu || millis() - pmu_at < 100) return;
  pmu_at = millis();
  uint8_t reg = 0x49, st = 0;
  if (i2c_master_transmit_receive(pmu, &reg, 1, &st, 1, 20) != ESP_OK) return;
  const bool drop = halo_asleep();
  if (!(st &= 0x0C)) return;
  const uint8_t clr[2] = {0x49, st};
  i2c_master_transmit(pmu, clr, 2, 20);
  if (drop) return (void)LOG("pwr: pressed while asleep — ignored\n");
  const uint8_t ev = (st & 0x08 ? HALO_PWR_CLICK : 0) | (st & 0x04 ? HALO_PWR_LONG : 0);
  __atomic_fetch_or(&pwr_ev, ev, __ATOMIC_RELAXED);
  LOG("pwr:%s%s\n", ev & HALO_PWR_CLICK ? " click" : "", ev & HALO_PWR_LONG ? " long" : "");
}

uint8_t halo_pwr_event() {
  return __atomic_exchange_n(&pwr_ev, 0, __ATOMIC_RELAXED);
}

uint8_t ht_rev() {
  return rev;
}

i2c_master_dev_t *ht_dev(int which) {  // power lab: 0 — touch, 1 — AXP2101, 2 — expander (no probe: a sleeping touch
  return which == 0 ? dev : which == 1 ? pmu : exio;  // chip would not answer one)
}

static volatile int8_t lp_want = -1;  // touch chip 0xFE to write after the next report (−1 — nothing pending)
static volatile bool lp_asleep;       // the board sleeps: the chip stays in its low-power scan
static volatile bool tp_reset;        // asked to bring the chip out of that scan by its reset pin
static bool touch_settings(bool low_power);

// The chip out of its low-power scan with no touch to wake it: only its reset pin does that (in that scan it does not
// answer I2C). As at start (ht_bus_begin): EXIO2 low for 20 ms, 150 ms to come up, then its settings again. The board
// must not fall asleep for real with the chip held in reset — it could not wake by touch: not started if it sleeps
// again already, and held awake (halo_stay_awake) until done
static void touch_wake_reset() {
  uint8_t r = 0x01, out = 0;
  ht_bus_lock();
  const bool go = !lp_asleep && i2c_master_transmit_receive(exio, &r, 1, &out, 1, 20) == ESP_OK;
  if (go) halo_stay_awake(true);
  const bool low = go && reg_write(exio, 0x01, out & ~(1 << HALO_EXIO_TP_RST));
  ht_bus_unlock();
  if (low) {
    vTaskDelay(pdMS_TO_TICKS(20));
    ht_bus_lock();
    for (int i = 0; i < 5 && !reg_write(exio, 0x01, out | 1 << HALO_EXIO_TP_RST); i++) vTaskDelay(2);
    ht_bus_unlock();
    vTaskDelay(pdMS_TO_TICKS(150));
    ht_bus_lock();
    // Asleep again meanwhile — then its low-power scan, as the sleep wanted. A chip slow to come up or a glitch: tried
    // again; still not taken — all of it stays pending for the next report (lp_want), not only 0xFE: left at its reset
    // defaults the chip reports only changes, and a finger held still was "lifted" by the 60 ms silence
    bool done = false;
    for (int i = 0; i < 5 && !done; i++) {
      done = touch_settings(lp_asleep);
      if (!done) ht_bus_unlock(), vTaskDelay(pdMS_TO_TICKS(20)), ht_bus_lock();
    }
    if (done && !lp_asleep) lp_want = -1;
    ht_bus_unlock();
  }
  if (go) halo_stay_awake(false);
}

static void touch_task(void *) {
  static uint32_t motion_at;
  for (;;) {
    if (tp_reset) tp_reset = false, touch_wake_reset();
    ht_bus_lock();
    pmu_poll();
    battery_poll();
    ht_bus_unlock();
    if (millis() - motion_at >= 100) motion_at = millis(), hp_motion_poll();
    if (!ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(60))) {  // 60 ms without reports — the finger is gone
      if (hist_n) release("timeout");
      continue;
    }
    if (tp_reset) continue;  // the reset first: until it, the chip would not answer
    const uint32_t t = irq_us;
    static const uint8_t reg = 0x02;
    uint8_t b[5] = {};
    ht_bus_lock();
    const bool ok = i2c_master_transmit_receive(dev, &reg, 1, b, sizeof(b), 20) == ESP_OK;
    ht_bus_unlock();
    if (!ok) continue;
    // A pending setting: the chip has answered, so it is awake — whatever the report says. (It used to be written only
    // with a finger down: after a quick tap the one report read was the lift, and the setting stayed unwritten)
    // Checked and written under the bus lock, as ht_touch_low_power sets it: read outside, a sleep starting in
    // between (low-power scan written) was overwritten with the stale "full scan" — the chip scanned at full rate
    // through the whole sleep. All the settings, for the scan the board wants now
    if (lp_want >= 0) {
      ht_bus_lock();
      if (lp_want >= 0 && touch_settings(lp_asleep)) lp_want = -1;
      ht_bus_unlock();
    }
    const int n = b[0] & 0x0F;
    if (!n || n > 2 || (rev == HALO_REV_V1 && (b[1] >> 6) == 1)) {  // nobody, or (FT3168) a "lifted" event
      release("lift");
      continue;
    }
    const int x = (b[1] & 0x0F) << 8 | b[2], y = (b[3] & 0x0F) << 8 | b[4];
    const HaloTouchSample s = {(int16_t)constrain(x, 0, HALO_W - 1), (int16_t)constrain(y, 0, HALO_H - 1), t};
    portENTER_CRITICAL(&hist_mux);
    hist_head = (hist_head + 1) % HIST;
    hist[hist_head] = s;
    if (hist_n < HIST) hist_n++;
    portEXIT_CRITICAL(&hist_mux);
    trace_mark(TR_TOUCH_READ, s.x, s.y);
    if (!reports++) downs++, down_x = s.x, down_y = s.y, LOG("touch down %d,%d\n", s.x, s.y);
    last_x = s.x, last_y = s.y;
  }
}

// Read a report now (its interrupt may have been missed: halo_power.cpp turns it off in sleep). The report's time is
// now as well: the interrupt's own is from before the sleep
void ht_kick() {
  irq_us = (uint32_t)esp_timer_get_time();
  if (task) xTaskNotifyGive(task);
}

// A device on the bus: probed and added once, the same handle from then on (it used to add a bus device on every
// call, and the driver keeps them all: power reg from a script ate the heap — 3 KB per 40 calls). The probe gets three
// tries: one missed answer at start must not cost the chip — the expander, the power chip — for the whole run
#define KNOWN_MAX 12
static struct {
  uint8_t addr;
  i2c_master_dev_handle_t h;
} known[KNOWN_MAX];
static int known_n;

i2c_master_dev_t *ht_i2c_device(uint8_t addr) {
  if (!bus) return nullptr;
  i2c_master_dev_handle_t h = nullptr;
  ht_bus_lock();
  for (int i = 0; i < known_n && !h; i++)
    if (known[i].addr == addr) h = known[i].h;
  if (!h && known_n < KNOWN_MAX) {
    bool there = false;
    for (int i = 0; i < 3 && !there; i++) {
      if (i) delay(10);
      there = i2c_master_probe(bus, addr, 50) == ESP_OK;
    }
    i2c_device_config_t dc = {};
    dc.dev_addr_length = I2C_ADDR_BIT_LEN_7, dc.device_address = addr, dc.scl_speed_hz = 400000;
    if (there && i2c_master_bus_add_device(bus, &dc, &h) == ESP_OK) known[known_n++] = {addr, h};
    else h = nullptr;
  }
  ht_bus_unlock();
  return h;
}

HaloI2c halo_i2c(uint8_t addr) {
  return ht_i2c_device(addr);
}

bool halo_i2c_write(HaloI2c d, uint8_t reg, uint8_t val) {
  const uint8_t w[2] = {reg, val};
  if (!d) return false;
  ht_bus_lock();
  const bool ok = i2c_master_transmit(d, w, 2, 20) == ESP_OK;
  ht_bus_unlock();
  return ok;
}

bool halo_i2c_read(HaloI2c d, uint8_t reg, uint8_t *buf, int n) {
  if (!d) return false;
  ht_bus_lock();
  const bool ok = i2c_master_transmit_receive(d, &reg, 1, buf, n, 20) == ESP_OK;
  ht_bus_unlock();
  return ok;
}

static bool reg_write(i2c_master_dev_handle_t d, uint8_t r, uint8_t v) {
  const uint8_t w[2] = {r, v};
  return i2c_master_transmit(d, w, 2, 20) == ESP_OK;
}

bool ht_bus_begin() {
  if (bus) return true;
  bus_mx = xSemaphoreCreateMutex();
  i2c_master_bus_config_t bc = {};
  bc.i2c_port = I2C_NUM_0;
  bc.sda_io_num = (gpio_num_t)HALO_PIN_SDA;
  bc.scl_io_num = (gpio_num_t)HALO_PIN_SCL;
  bc.clk_source = I2C_CLK_SRC_DEFAULT;
  bc.glitch_ignore_cnt = 7;
  bc.flags.enable_internal_pullup = 1;
  if (i2c_new_master_bus(&bc, &bus) != ESP_OK) return LOG("board: I2C bus FAILED\n"), false;
  exio = ht_i2c_device(0x20);
  if (!exio) return LOG("board: IO expander TCA9554 NOT FOUND\n"), false;
  // Outputs: EXIO0–2 (panel reset, its power, touch reset) and EXIO7 (card CS — high); the rest are inputs
  reg_write(exio, 0x01, 0x80);  // levels first (resets low), then the direction — no glitch
  reg_write(exio, 0x03, 0x78);
  delay(20);
  reg_write(exio, 0x01, 0x87);  // everything high: the panel is powered, the resets released
  delay(150);
  // Revision — by the touch chip. A few tries: with one missed answer the board would run as "V2, no touch" until a
  // restart
  for (int i = 0; i < 5 && !tp_addr; i++) {
    if (i) delay(20);
    for (uint8_t a : {(uint8_t)0x15, (uint8_t)0x38})
      if (i2c_master_probe(bus, a, 50) == ESP_OK) {
        tp_addr = a, rev = a == 0x15 ? HALO_REV_V2 : HALO_REV_V1;
        break;
      }
  }
  LOG("board: AMOLED-1.8 %s\n", rev == HALO_REV_V2 ? "V2 (CO5300, CST820)" : rev == HALO_REV_V1 ? "V1 (SH8601, FT3168)"
                                                                                                 : "— touch NOT FOUND (taken as V2)");
  if (!rev) rev = HALO_REV_V2;
  return true;
}

// Touch chip settings — at start and after a reset of the chip (power lab). A report on every touch frame while the
// finger is on the screen (not only on changes: otherwise a finger held still would be "released" by the silence
// after 60 ms). CST820: low_power — its own low-power scan after 2 s without a touch (0xF9 = 2 s, 0xFE = 0; the chip
// comes out of reset with 0xFE = 1, never). It then scans slowly and does not answer I2C until touched; the touch that
// wakes it still raises INT (the task reads only on INT). FT3168 (V1, untested): left as it comes
static bool touch_settings(bool low_power) {  // the bus is held; true — all of them were taken
  if (rev == HALO_REV_V1) return reg_write(dev, 0xA4, 0x01);
  const bool a = reg_write(dev, 0xFA, 0x40), b = reg_write(dev, 0xF9, 0x02);
  return reg_write(dev, 0xFE, low_power ? 0x00 : 0x01) && a && b;
}

void ht_touch_setup(bool low_power) {
  if (!dev) return;
  ht_bus_lock();
  touch_settings(low_power);
  ht_bus_unlock();
}

// The low-power scan only while the board sleeps (halo_power.cpp): in it the chip notices a touch late, and a light,
// quick swipe was sometimes missed — while the screen is in use it scans at full rate. Switching it on: the chip is
// scanning at full rate and answers at once. Off: in its low-power scan it does not answer I2C. Woken by a touch, the
// chip is awake: the setting is written after the next report the task reads (the sleep asks it to read one now:
// ht_kick). Woken by anything else (reset = true: BOOT, motion, the wake command), no report would come and the chip
// stayed in its low-power scan with the screen in use, until the first touch: it is brought out by its reset pin
// (touch_wake_reset, in the touch task — 170 ms)
void ht_touch_low_power(bool on, bool reset) {
  if (!dev || rev != HALO_REV_V2) return;
  ht_bus_lock();  // with the touch task's pending write: one or the other, never a stale one after this
  lp_asleep = on;
  if (on) lp_want = -1, tp_reset = false, reg_write(dev, 0xFE, 0x00);
  else lp_want = 0x01, tp_reset = reset;
  ht_bus_unlock();
  if (!on && reset) ht_kick();  // the touch task: now, not when its wait runs out
}

// AXP2101 ALDO1 (A3V3: the codec's analog supply and the mic) — on only while sound runs (halo_audio.cpp)
void ht_pmu_aldo1(bool on) {
  if (!pmu) return;
  ht_bus_lock();
  pmu_update(0x90, on ? 0x00 : 0x01, on ? 0x01 : 0x00);
  ht_bus_unlock();
}

bool ht_begin() {
  if (!bus) return false;
  bool found = false;
  if (tp_addr) {
    dev = ht_i2c_device(tp_addr);
    found = dev != nullptr;
    ht_touch_setup(false);  // full scan; the low-power one only in sleep
  }
  // Power chip: interrupts for a short and a long PWR press (register 0x41, bits 3 and 2); clear the old flags
  pmu = ht_i2c_device(0x34);
  if (pmu) {
    pmu_update(0x41, 0x00, 0x0C);
    reg_write(pmu, 0x49, 0x0F);
    // Battery ADC, battery detection, fuel gauge
    pmu_update(0x30, 0x00, 0x01), pmu_update(0x68, 0x00, 0x01), pmu_update(0x18, 0x00, 0x08);
    // The TS pin is not a temperature sensor (XPowersLib disableTSPinMeasure): function "external input", its ADC off
    pmu_update(0x50, 0x0F, 0x10);
    pmu_update(0x30, 0x02, 0x00);
    // Rails with nothing on them (schematic: only DCDC1 → VCC3V3 and ALDO1 → A3V3 are wired; DCDC2–4 have no
    // inductor, ALDO2–4 go to test pads, BLDO1–2, CPUSLDO and DLDO1–2 to nothing) — off. The chip comes up with them
    // all on (0x80 = 0x0F, 0x90 = 0xFF, 0x91 = 0x01). ALDO1 too, until the first sound (halo_audio.cpp)
    pmu_update(0x80, 0x0E, 0x01);  // DCDC2, DCDC3, DCDC4; bit 0 — DCDC1, the 3.3 V this runs on — never written as 0
    reg_write(pmu, 0x90, 0x00);    // ALDO1–4, BLDO1–2, CPUSLDO, DLDO1
    pmu_update(0x91, 0x01, 0x00);  // DLDO2
  }
  halo_command("battery", [](const char *) {
    const HaloBattery b = halo_battery();
    LOG("battery: %s, %d%%, %u mV, usb %s, %s\n", b.present ? "present" : "none", b.percent, b.mv, b.usb ? "yes" : "no",
        b.charging ? "charging" : "not charging");
  });
  halo_command("pwr", [](const char *a) {  // pwr / pwr long — the same as pressing the PWR button
    __atomic_fetch_or(&pwr_ev, strstr(a, "long") ? HALO_PWR_LONG : HALO_PWR_CLICK, __ATOMIC_RELAXED);
  });

  xTaskCreatePinnedToCore(touch_task, "halo_touch", 3072, nullptr, 12, &task, 0);
  gpio_config_t io = {};
  io.pin_bit_mask = 1ull << HALO_PIN_TP_INT;
  io.mode = GPIO_MODE_INPUT;
  io.pull_up_en = GPIO_PULLUP_ENABLE;
  io.intr_type = GPIO_INTR_NEGEDGE;
  gpio_config(&io);
  gpio_install_isr_service(ESP_INTR_FLAG_IRAM);
  gpio_isr_handler_add((gpio_num_t)HALO_PIN_TP_INT, tp_isr, nullptr);
  LOG("touch: %s %s, PWR button (AXP2101) %s\n", rev == HALO_REV_V1 ? "FT3168" : "CST820", found ? "ok" : "NOT FOUND",
      pmu ? "ok" : "NOT FOUND");
  return found;
}
