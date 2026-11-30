// Sleep and wake-up for Halo: light sleep of the ESP32 — memory and program stay, the board goes on where it
// stopped, the picture is back in ~20–35 ms — and the motion sensor that can wake it. docs/halo.md, section 12.
//
// The sketch asks (halo_sleep) inside update; the frame engine calls hp_frame_end() once that frame is on the
// display, and the board sleeps right there. Wake-ups: a touch (touch INT, GPIO21, low), BOOT (GPIO0, low), motion
// (after halo_motion_begin), a timer. The next update sees halo_woke().
// Motion on the AMOLED-1.8: the sensor's INT1 goes only to the IO expander, whose own INT reaches no GPIO — so it
// cannot wake the chip. The sensor is polled instead: every 100 ms by the touch task while awake, and in sleep by a
// timer every motion_poll_ms (250 ms; command motion poll N): a short wake-up — read its status, sleep on if it has
// seen no motion. The command motion shows how long those wake-ups keep the chip up.
// On USB power, or while someone holds halo_stay_awake (Wi-Fi), the board only pretends: a really sleeping board
// leaves the USB port silent and cannot be flashed. The same wake-ups are then watched once a frame, the CPU at 80 MHz.
// Time during sleep is counted by the RTC slow clock. The default one, the slow RC oscillator (~140 kHz), ran 0.54 %
// fast in light sleep (half a minute per hour asleep); the fast RC oscillator / 256 (~70 kHz) — 0.03–0.06 %. It is
// switched over before the first sleep and kept running during sleep; ESP-IDF measures it against the crystal on
// every way into sleep (clock_prepare).
#include "halo_internal.h"

#include <driver/gpio.h>
#include <esp_sleep.h>
#include <soc/rtc.h>

// ---------- Motion sensor: wake-on-motion (register sequence as SensorLib configWakeOnMotion) ----------
static HaloI2c imu;
static volatile bool imu_on;
static volatile uint32_t imu_seen;  // polls that found motion
// The board wakes on motion only after lying still: pressing BOOT or putting it down in a hand moves it too. A burst
// starts with motion after at least SETTLE_US of quiet; motion wakes only if a burst started after the sleep did
#define SETTLE_US 1500000
static volatile uint32_t motion_poll_ms = 250;
static volatile uint32_t polls, poll_us;  // motion polls in real sleep and the time awake in them (entry + after wake)
static volatile int64_t imu_last_us = -SETTLE_US, imu_burst_us = -SETTLE_US;
static portMUX_TYPE imu_mux = portMUX_INITIALIZER_UNLOCKED;

// Has the sensor seen motion since the last look (the touch task and the sleep both look)? Its STATUS1 (0x2F), bit 2
// — wake-on-motion: set by a sample over the threshold, cleared by reading it (on the board: 0x04, then 0x00; the
// same bit in SensorLib). It used to be the level of INT1 on the IO expander, which the sensor flips on every such
// sample: an even number of them between two looks left the level as it was, and that motion was not seen (with the
// threshold at 1 mg, where noise alone trips every sample: 3 of 10 looks a second)
void hp_motion_poll() {
  uint8_t st = 0;
  if (!imu_on || !halo_i2c_read(imu, 0x2F, &st, 1) || !(st & 0x04)) return;
  const int64_t t = esp_timer_get_time();
  portENTER_CRITICAL(&imu_mux);
  if (t - imu_last_us >= SETTLE_US) imu_burst_us = t;
  imu_last_us = t, imu_seen++;
  portEXIT_CRITICAL(&imu_mux);
}

static int64_t imu_burst() {
  portENTER_CRITICAL(&imu_mux);
  const int64_t b = imu_burst_us;
  portEXIT_CRITICAL(&imu_mux);
  return b;
}

static uint8_t imu_reg(uint8_t r) {
  uint8_t v = 0;
  halo_i2c_read(imu, r, &v, 1);
  return v;
}

static bool imu_wait(uint8_t r, uint8_t mask, uint8_t want) {
  for (int i = 0; i < 100; i++) {
    if ((imu_reg(r) & mask) == want) return true;
    delay(5);
  }
  return false;
}

bool halo_motion_begin(int mg) {
  if (!imu) imu = halo_i2c(0x6B);
  const uint8_t who = imu ? imu_reg(0x00) : 0;
  if (who != 0x05) return LOG("motion: QMI8658 not found (who am i 0x%02x)\n", who), false;
  halo_i2c_write(imu, 0x60, 0xB0);  // reset; done when 0x4D reads 0x80
  if (!imu_wait(0x4D, 0xFF, 0x80)) return LOG("motion: QMI8658 reset failed\n"), false;
  halo_i2c_write(imu, 0x02, 0x40);                            // CTRL1: address auto-increment, INT pins off
  halo_i2c_write(imu, 0x08, 0x00);                            // CTRL7: sensors off
  halo_i2c_write(imu, 0x03, 0x2C);                            // CTRL2: ±8 g, low-power 128 Hz
  halo_i2c_write(imu, 0x0B, (uint8_t)constrain(mg, 1, 255));  // CAL1_L: threshold, 1 mg per step
  halo_i2c_write(imu, 0x0C, 0x80 | 0x20);                     // CAL1_H: INT1 starting high, skip 32 samples
  halo_i2c_write(imu, 0x0A, 0x08);                            // CTRL9: apply the settings, wait, acknowledge
  const bool done = imu_wait(0x2D, 0x80, 0x80);
  halo_i2c_write(imu, 0x0A, 0x00);
  imu_wait(0x2D, 0x80, 0x00);
  halo_i2c_write(imu, 0x08, 0x01);       // CTRL7: accelerometer on
  halo_i2c_write(imu, 0x02, 0x40 | 0x08);  // CTRL1: INT1 output on
  imu_reg(0x2F);  // a flag from before these settings is not motion
  imu_on = true;
  halo_command("motion", [](const char *a) {
    if (!strncmp(a, "poll", 4)) motion_poll_ms = constrain(atoi(a + 4), 50, 5000);
    LOG("motion: seen in %lu polls, last burst %.1f s ago; in sleep polled every %lu ms: %lu polls, %.0f us awake "
        "each\n", (unsigned long)imu_seen, (esp_timer_get_time() - imu_burst()) / 1e6f,
        (unsigned long)motion_poll_ms, (unsigned long)polls, polls ? (float)poll_us / polls : 0.0f);
  });
  LOG("motion: wake-on-motion %d mg (QMI8658, its status polled over I2C)%s\n", mg,
      done ? "" : ", settings NOT confirmed");
  return done;
}

uint32_t halo_motion_count() {
  return imu_seen;
}

// ---------- Sleep ----------
static volatile bool req;
static volatile uint32_t req_ms;
static volatile int holds;
static volatile bool on_usb_ok;
static bool asleep, boot_armed, touch_armed, told_usb;
static uint32_t sleep_ms;
static int64_t asleep_at_us;
static uint8_t woke;
static bool clock_ready;
static uint32_t downs_at_sleep;  // the touch chip's count of touches when the sleep began (the waking one comes next)

void halo_sleep(uint32_t ms) {
  req_ms = ms, req = true;
}

static volatile bool wake_req;

void halo_wake() {
  wake_req = true;
}

uint8_t halo_woke() {
  return woke;
}

bool halo_asleep() {
  return asleep;
}

void halo_sleep_on_usb(bool on) {
  on_usb_ok = on;
}

void halo_stay_awake(bool hold) {
  __atomic_add_fetch(&holds, hold ? 1 : -1, __ATOMIC_RELAXED);
}

static const char *wake_name(uint8_t w) {
  return w == HALO_WAKE_TOUCH ? "touch" : w == HALO_WAKE_BOOT ? "BOOT" : w == HALO_WAKE_MOTION ? "motion" : "timer";
}

// The slow clock keeps time while asleep: the fast RC oscillator / 256 instead of the slow RC one. It is not measured
// here: esp_light_sleep_start() measures it against the 40 MHz crystal itself on every way in, over 10 of its cycles
// (0.15 ms), and counts the sleep by that. A measurement of our own used to sit here (1024 cycles — 15 ms — every 5
// minutes): its result was replaced before any sleep used it (set to twice the right value before a sleep, the value
// was right again after it, and so was the sleep's length). Compared on the board, the 10-cycle measurement came out
// 0.06–0.09 % above the 1024-cycle one, four times out of four — about the drift measured in sleep. What that costs
// over a day the sketch takes back from the real-time clock after every sleep
static void clock_prepare() {
  if (clock_ready) return;
  rtc_clk_8m_enable(true, true);
  rtc_clk_slow_src_set(SOC_RTC_SLOW_CLK_SRC_RC_FAST_D256);
  esp_sleep_pd_config(ESP_PD_DOMAIN_RC_FAST, ESP_PD_OPTION_ON);
  clock_ready = true;
}

static bool finger_down() {
  HaloTouchSample s;
  return halo_touch_samples(&s, 1) > 0;
}

static bool motion_new() {  // the board was lying still, and then it moved — after it was put to sleep
  return imu_on && imu_burst() > asleep_at_us;
}

// One light sleep; motion — whether to look at the motion sensor (a timer every motion_poll_ms: it cannot wake the
// chip itself). 0 — woke only to look, and nothing moved. The log line is the caller's: some wake-ups are internal
static uint8_t sleep_now(uint32_t ms, bool motion) {
  const int64_t t_in = esp_timer_get_time();
  clock_prepare();
  ht_bus_lock();  // the touch task is not in the middle of an I2C transfer
  const gpio_num_t tp = (gpio_num_t)HALO_PIN_TP_INT, boot = (gpio_num_t)HALO_PIN_BOOT;
  // The touch pin's own interrupt is off for the sleep. Its wake-up is by level, and so would be its interrupt: a
  // level that stays fired it again and again — core 1 frozen, the interrupt watchdog rebooted the board, and the
  // level setting, which survives the reboot, crashed the next start too: safe mode, a black screen
  // (experiments/SleepLab: storm 0). The wake-up itself does not need the interrupt
  gpio_intr_disable(tp);
  gpio_wakeup_enable(tp, GPIO_INTR_LOW_LEVEL);
  gpio_wakeup_enable(boot, GPIO_INTR_LOW_LEVEL);
  const uint32_t pm = motion_poll_ms;
  const bool poll = motion && (!ms || ms > pm);
  if (poll) ms = pm;
  esp_sleep_enable_gpio_wakeup();
  if (ms) esp_sleep_enable_timer_wakeup(ms * 1000ull);
  const int64_t t_sleep = esp_timer_get_time();
  esp_light_sleep_start();
  const int64_t t_wake = esp_timer_get_time();
  // Who woke us — at once (a touch pulse is short)
  const int lb = gpio_get_level(boot);
  const esp_sleep_wakeup_cause_t c = esp_sleep_get_wakeup_cause();
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
  // gpio_wakeup_disable also switches the pin interrupt off: give the touch back its edges
  gpio_wakeup_disable(tp), gpio_set_intr_type(tp, GPIO_INTR_NEGEDGE), gpio_intr_enable(tp);
  gpio_wakeup_disable(boot);
  ht_bus_unlock();
  uint8_t w = c == ESP_SLEEP_WAKEUP_TIMER ? HALO_WAKE_TIMER : !lb ? HALO_WAKE_BOOT : HALO_WAKE_TOUCH;
  if (w == HALO_WAKE_TIMER && poll) {  // woke to look at the sensor
    const uint32_t seen = imu_seen;
    hp_motion_poll();
    polls++, poll_us += (uint32_t)((t_sleep - t_in) + (esp_timer_get_time() - t_wake));
    if (imu_seen == seen) return 0;
    w = HALO_WAKE_MOTION;
  }
  if (w != HALO_WAKE_TIMER) ht_kick();  // the report whose pulse woke the board: its interrupt was off
  // A finger moves the board too: give the touch task a moment to read a report — a finger there means a touch
  if (w == HALO_WAKE_MOTION) {
    vTaskDelay(pdMS_TO_TICKS(4));
    if (finger_down()) w = HALO_WAKE_TOUCH;
  }
  return w;
}

// Asleep for real until a wake-up the sketch should see. Motion that is not new (the board still moving since it
// was put to sleep) — 300 ms deaf to motion, then listen again: ~3 short wake-ups a second while it is carried.
// WAKE_USB is not a wake-up: USB power has arrived. Nothing else would notice (the touch task, which reads the power
// chip, does not run in sleep) and the port stayed dead until something woke the board. So once a second, between the
// short wake-ups, the power chip is asked (one read), and on USB the board goes on staying up instead (hp_frame_end)
#define WAKE_USB 0xFF
static uint8_t sleep_real() {
  static int64_t deaf_until, usb_at;
  int quiet = 0;
  for (;;) {
    const int64_t now = esp_timer_get_time(), gone_ms = (now - asleep_at_us) / 1000;
    if (sleep_ms && gone_ms >= sleep_ms) return HALO_WAKE_TIMER;
    // The sensor's flag clears when read, and the touch task reads it too (every 100 ms of its own, also in the
    // moments between these short sleeps): motion it took away was never seen here, and the pick-up did not wake the
    // board. Whoever read it, a new burst is in imu_burst_us
    if (imu_on && now >= deaf_until && motion_new()) {
      vTaskDelay(pdMS_TO_TICKS(4));  // as in sleep_now: a finger moves the board too
      return finger_down() ? HALO_WAKE_TOUCH : HALO_WAKE_MOTION;
    }
    if (!on_usb_ok && now - usb_at >= 1000000) {
      usb_at = now;
      if (ht_usb_check()) return WAKE_USB;
    }
    uint32_t ms = sleep_ms ? (uint32_t)(sleep_ms - gone_ms) : 0;
    const bool deaf = now < deaf_until;
    if (deaf) {
      const uint32_t d = (uint32_t)((deaf_until - now) / 1000) + 1;
      ms = ms ? min(ms, d) : d;
    }
    const uint8_t w = sleep_now(ms, imu_on && !deaf);
    if (!w) continue;  // looked at the motion sensor: still
    if (w == HALO_WAKE_TIMER && !(sleep_ms && (esp_timer_get_time() - asleep_at_us) / 1000 >= sleep_ms)) {
      quiet++;
      continue;  // the end of a deaf spell, not the sketch's timer
    }
    if (w == HALO_WAKE_MOTION && !motion_new()) {
      deaf_until = esp_timer_get_time() + 300000, quiet++;
      continue;
    }
    if (quiet) LOG("sleep: %d wake-ups on motion that was not new (still moving since sleep)\n", quiet);
    return w;
  }
}

// Power lab: a real light sleep of ms, on USB too (the port drops off and comes back), ended early by a touch or BOOT.
// The screen stays as it is; the sketch's sleep state is not touched
static volatile uint32_t nap_ms;

void hp_nap(uint32_t ms) {
  nap_ms = ms;
}

void hp_nap_poll() {
  const uint32_t ms = nap_ms;
  if (!ms) return;
  nap_ms = 0;
  delay(30);  // the reply to the command out of the port first
  hf_cpu(false);
  ha_sleep();
  const uint32_t downs0 = ht_touch_downs();
  const int64_t t0 = esp_timer_get_time();
  uint8_t w = 0;
  for (;;) {
    const int64_t gone = (esp_timer_get_time() - t0) / 1000;
    if (gone >= ms) break;
    w = sleep_now(ms - (uint32_t)gone, false);
    if (w && w != HALO_WAKE_TIMER) break;
    w = 0;
  }
  if (w == HALO_WAKE_TOUCH) hu_swallow_touch(downs0), ht_kick();
  if (w == HALO_WAKE_BOOT) hf_swallow_boot();
  LOG("power: nap %.1f s, %s\n", (esp_timer_get_time() - t0) / 1e6f, w ? (w == HALO_WAKE_BOOT ? "woke by BOOT" : "woke by touch")
                                                                         : "timer");
}

// Staying up while "asleep" (USB power, held awake, BOOT or a finger still down): those frames only look for a
// wake-up, nothing is drawn — the frame engine drops the CPU to 80 MHz by itself (halo_frame.cpp: hf_cpu). Before a
// real sleep it is dropped at once: the wake-ups in it (motion polls) then run at 80 MHz too
void hp_frame_end() {
  woke = 0;
  if (req) {
    req = false, wake_req = false;
    if (!asleep)
      asleep_at_us = esp_timer_get_time(), boot_armed = touch_armed = false, downs_at_sleep = ht_touch_downs(),
      ht_touch_low_power(true);
    sleep_ms = req_ms, asleep = true;
  }
  const bool wake_now = wake_req;
  wake_req = false;
  if (!asleep) return;
  const int64_t gone_ms = (esp_timer_get_time() - asleep_at_us) / 1000;
  // BOOT and a touch count once released: the press or tap that put the board to sleep is not a wake-up
  const bool boot_up = gpio_get_level((gpio_num_t)HALO_PIN_BOOT), finger = finger_down();
  if (boot_up) boot_armed = true;
  if (!finger) touch_armed = true;
  uint8_t w = 0;
  bool real = false;  // it was a real sleep that ended
  // The wake command first: on the frame of Always On's minute timer it used to be taken for that timer, and the watch
  // went back to sleep
  if (wake_now) w = HALO_WAKE_TOUCH;
  else if (sleep_ms && gone_ms >= sleep_ms) w = HALO_WAKE_TIMER;
  else if (boot_armed && !boot_up) w = HALO_WAKE_BOOT;
  else if (touch_armed && finger) w = HALO_WAKE_TOUCH;
  else if (motion_new()) w = HALO_WAKE_MOTION;
  if (w) {
    LOG("sleep: %.1f s up (USB or held), woke by %s\n", gone_ms / 1000.0f, wake_name(w));
  } else {
    const HaloBattery b = halo_battery();
    const bool usb = !b.ok || b.usb;  // no data yet — as on USB: stay up
    // Really asleep: nobody holds the board up, it is not on USB (or allowed), BOOT and the finger are up
    if (!holds && (!usb || on_usb_ok) && boot_up && !finger) {
      hf_cpu(false);
      ha_sleep();  // the sound's own switch-off, 3 s after it goes quiet, does not run in sleep
      w = sleep_real();
      if (w == WAKE_USB) {
        w = 0;
        LOG("sleep: %.1f s, USB power arrived — staying up from here\n", (esp_timer_get_time() - asleep_at_us) / 1e6f);
      } else {
        real = true;
        LOG("sleep: %.1f s, woke by %s\n", (esp_timer_get_time() - asleep_at_us) / 1e6f, wake_name(w));
      }
    } else if (usb && !on_usb_ok && !told_usb) {
      told_usb = true;
      LOG("sleep: on USB power — staying up (80 MHz once still), waking the same way (halo_sleep_on_usb to really sleep)\n");
    }
  }
  if (!w) return;
  // A finger woke it (after a real sleep its report may still be on its way; staying up, it is there): that touch is
  // not a press, and the touch chip is awake. The wake command is "a touch" with no finger: nothing to swallow (a tap
  // sent right after it must work). And with no finger the chip is still in its low-power scan: its reset pin — but
  // not on a timer: Always On wakes once a minute only to sleep on
  const bool touched = w == HALO_WAKE_TOUCH && (real || finger);
  ht_pwr_drop();  // a PWR press during the sleep is not a press either (before "asleep" goes: no gap for the poll)
  asleep = false, woke = w;
  ht_touch_low_power(false, !touched && w != HALO_WAKE_TIMER);
  if (touched) hu_swallow_touch(downs_at_sleep), ht_kick();  // a report read now: the chip's setting goes out after it
  if (w == HALO_WAKE_BOOT) hf_swallow_boot();
}
