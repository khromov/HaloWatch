// Halo's own display driver for the AMOLED-1.8 (QSPI): CO5300 (board V2) or SH8601 (V1) — the protocol and the power-on
// are the same for both (Waveshare sends both the same table), the difference is the column offset: 16 for the CO5300
// on this panel, 0 for the SH8601.
//
// The SPI2 bus is ours alone (in AmoledBoard it was shared with Arduino_GFX and acquired for every frame — 0.06 ms, and
// the window of the first band went through the driver — another 0.21 ms). The ESP-IDF driver is needed only at
// start-up: to power on the panel and set up the SPI registers for three kinds of transfer. We remember them and from
// then on repeat them ourselves, from IRAM.
//
// Protocol (CO5300 and SH8601):
//   * a command — on one line: byte 0x02, address 0x00 command 0x00, data;
//   * pixels — on four lines: byte 0x32, address 0x00 0x3C 0x00 ("write continue"), RGB565 high byte first;
//   * the window: CASET (0x2A, columns shifted by x_off), PASET (0x2B, rows), RAMWR (0x2C). The window start is even,
//     the end is odd (as both datasheets say). The window runs to the bottom of the screen: the next band right
//     below this one with the same columns goes without window commands;
//   * CS (GPIO12) is our own: low for the duration of a transfer. Panel reset and power are on the IO expander
//     (halo_touch.cpp: ht_bus_begin, before this).
// Band queue: each band is in its own DMA buffer. It is sent by the DMA channel's "all sent" interrupt (TOTAL_EOF): one
// band is over — the next starts right away. A free buffer is waited for on a semaphore (the core sleeps instead of
// spinning in a loop: that cost 2–4 ms per frame in AmoledBoard).
#include "halo_internal.h"

#include <driver/gpio.h>
#include <driver/spi_master.h>
#include <esp_intr_alloc.h>
#include <hal/dma_types.h>
#include <hal/gdma_ll.h>
#include <hal/spi_ll.h>
#include <soc/gdma_channel.h>

#define MAX_PX (HALO_ROWS * HALO_W)
#define MAX_BUFS 4

static spi_device_handle_t dev_init, dev_fast;

struct Shape {  // SPI registers for one kind of transfer — as the driver set them
  uint32_t ctrl, user, user1, user2, misc;
};
enum { SHAPE_CMD4, SHAPE_CMD0, SHAPE_PX };
static DRAM_ATTR Shape shapes[3];
static DRAM_ATTR dma_descriptor_t desc[(MAX_PX * 2 + 4091) / 4092];
static int dma_ch = -1;
static int x_off;  // the panel's column offset
static intr_handle_t dma_intr;

struct Job {
  const uint16_t *buf;
  int bytes;
  bool win;
  uint32_t caset, paset;  // 4 bytes of window data, as in register W0
  uint16_t y;
};
static uint16_t *bufs[MAX_BUFS];
static int nbufs, next_buf;
static DRAM_ATTR Job jobs[MAX_BUFS];
static DRAM_ATTR volatile int q_head, q_count, fly = -1;
static DRAM_ATTR uint32_t fly_t;
static DRAM_ATTR SemaphoreHandle_t free_sem;
static portMUX_TYPE q_mux = portMUX_INITIALIZER_UNLOCKED;
static int last_x = -1, last_w, last_y;  // window of the previous band

// ---------- Own transfers (IRAM) ----------
static inline void IRAM_ATTR cs_low() {
  REG_WRITE(GPIO_OUT_W1TC_REG, 1u << HALO_PIN_CS);
}
static inline void IRAM_ATTR cs_high() {
  REG_WRITE(GPIO_OUT_W1TS_REG, 1u << HALO_PIN_CS);
}

static void IRAM_ATTR set_shape(int kind, uint32_t addr) {
  spi_dev_t *hw = &GPSPI2;
  const Shape &s = shapes[kind];
  spi_ll_clear_int_stat(hw);
  hw->ctrl.val = s.ctrl, hw->user.val = s.user, hw->user1.val = s.user1, hw->user2.val = s.user2;
  hw->misc.val = s.misc;
  hw->addr = addr << 8;  // 24 address bits — from the register's top bit
}

static inline void IRAM_ATTR go() {
  cs_low();
  spi_ll_apply_config(&GPSPI2);
  spi_ll_user_start(&GPSPI2);
}

static inline void IRAM_ATTR finish() {
  while (!spi_ll_usr_is_done(&GPSPI2)) {
  }
  cs_high();
}

// A command with 0..4 data bytes (from register W0, no DMA) — ~1 µs, waited for right here
static void IRAM_ATTR own_cmd(uint8_t cmd, uint32_t data, int n) {
  spi_dev_t *hw = &GPSPI2;
  set_shape(n ? SHAPE_CMD4 : SHAPE_CMD0, (uint32_t)cmd << 8);
  spi_ll_dma_tx_enable(hw, 0);
  if (n) {
    hw->data_buf[0] = data;
    spi_ll_set_mosi_bitlen(hw, n * 8);
  }
  go();
  finish();
}

static void IRAM_ATTR own_px(const uint16_t *buf, int bytes) {  // pixels over DMA, the end is not waited for
  spi_dev_t *hw = &GPSPI2;
  const uint8_t *p = (const uint8_t *)buf;
  int n = 0;
  for (int left = bytes; left > 0; n++) {
    const int len = left > 4092 ? 4092 : left;
    desc[n].dw0.size = len;
    desc[n].dw0.length = len;
    desc[n].dw0.suc_eof = 0;
    desc[n].dw0.owner = DMA_DESCRIPTOR_BUFFER_OWNER_DMA;
    desc[n].buffer = (void *)p;
    desc[n].next = &desc[n + 1];
    p += len, left -= len;
  }
  desc[n - 1].dw0.suc_eof = 1;
  desc[n - 1].next = nullptr;
  set_shape(SHAPE_PX, 0x003C00);  // Memory Write Continue
  spi_ll_set_mosi_bitlen(hw, bytes * 8);
  gdma_ll_tx_reset_channel(&GDMA, dma_ch);
  spi_ll_dma_tx_fifo_reset(hw);
  spi_ll_outfifo_empty_clr(hw);
  spi_ll_dma_tx_enable(hw, 1);
  gdma_ll_tx_clear_interrupt_status(&GDMA, dma_ch, GDMA_LL_EVENT_TX_TOTAL_EOF);
  gdma_ll_tx_set_desc_addr(&GDMA, dma_ch, (uint32_t)desc);
  gdma_ll_tx_start(&GDMA, dma_ch);
  go();
}

static void IRAM_ATTR kick() {  // under q_mux: the bus is free — the next band from the queue
  if (fly >= 0 || !q_count) return;
  const int i = q_head;
  const Job &j = jobs[i];
  if (j.win) own_cmd(0x2A, j.caset, 4), own_cmd(0x2B, j.paset, 4), own_cmd(0x2C, 0, 0);
  fly = i;
  fly_t = halo_trace_on ? trace_now() : 0;
  q_head = (i + 1) % nbufs, q_count--;
  own_px(j.buf, j.bytes);
}

static void IRAM_ATTR dma_isr(void *) {
  const uint32_t st = gdma_ll_tx_get_interrupt_status(&GDMA, dma_ch, false);
  gdma_ll_tx_clear_interrupt_status(&GDMA, dma_ch, st);
  if (!(st & GDMA_LL_EVENT_TX_TOTAL_EOF)) return;
  bool freed = false;
  portENTER_CRITICAL_ISR(&q_mux);
  if (fly >= 0) {
    finish();  // everything has gone into SPI — wait for the last bytes (~2 µs) and raise CS
    if (fly_t) trace_span(TR_DMA, fly_t, jobs[fly].y);
    fly = -1, freed = true;
    kick();
  }
  portEXIT_CRITICAL_ISR(&q_mux);
  if (!freed) return;
  BaseType_t woken = pdFALSE;
  xSemaphoreGiveFromISR(free_sem, &woken);  // outside the critical section
  if (woken) portYIELD_FROM_ISR();
}

// ---------- Queue watchdog ----------
// While Wi-Fi is running, DMA sometimes fails to deliver the bytes in time: SPI counts out its bits and stops
// (usr = 0), while data is left in the DMA queue — "all sent" (TOTAL_EOF) never comes, and frames would stall forever
// (that is what happened: sys showed dma busy, spi2 usr 0, fifo full). It is not the bus speed (the same at 40 MHz) and
// not the DMA channel priority. AmoledBoard in the same case counts the band as finished as soon as SPI has finished
// (blit_poll) — and so does this: the buffer has not been freed in 3 ms (a band takes 0.4 ms), SPI is idle, and no
// "all sent" — reset the channel, start the next band and redraw this one (its rows may have gone out with garbage) in
// the next frame
static volatile uint32_t stalls;

static void take_free() {
  while (xSemaphoreTake(free_sem, pdMS_TO_TICKS(3)) != pdTRUE) {
    int y = -1;
    portENTER_CRITICAL(&q_mux);
    if (fly >= 0 && spi_ll_usr_is_done(&GPSPI2) &&
        !(gdma_ll_tx_get_interrupt_status(&GDMA, dma_ch, true) & GDMA_LL_EVENT_TX_TOTAL_EOF)) {
      gdma_ll_tx_stop(&GDMA, dma_ch);
      gdma_ll_tx_reset_channel(&GDMA, dma_ch);
      spi_ll_dma_tx_fifo_reset(&GPSPI2);
      gdma_ll_tx_clear_interrupt_status(&GDMA, dma_ch, 0xFF);
      cs_high();
      y = jobs[fly].y, fly = -1;
      kick();
    }
    portEXIT_CRITICAL(&q_mux);
    if (y < 0) continue;
    xSemaphoreGive(free_sem);
    halo_damage(0, y, HALO_W - 1, y + HALO_ROWS - 1);
    if (++stalls == 1 || stalls % 100 == 0) LOG("display: DMA stalled %lu times (SPI ended first), queue restarted\n",
                                                (unsigned long)stalls);
  }
}

uint16_t *hd_buffer() {
  if (uxSemaphoreGetCount(free_sem) == 0) {
    const uint32_t t0 = trace_now();
    take_free();
    trace_span(TR_BLIT_WAIT, t0);
  } else {
    xSemaphoreTake(free_sem, 0);
  }
  return bufs[next_buf];
}

void hd_send(int x0, int y, int w, int rows) {
  const bool cont = x0 == last_x && w == last_w && y == last_y;
  const int x1 = x0 + x_off, x2 = x1 + w - 1, y2 = HALO_H - 1;  // the window — down to the bottom of the screen
  const uint8_t win[2][4] = {{(uint8_t)(x1 >> 8), (uint8_t)x1, (uint8_t)(x2 >> 8), (uint8_t)x2},
                             {(uint8_t)(y >> 8), (uint8_t)y, (uint8_t)(y2 >> 8), (uint8_t)y2}};
  last_x = x0, last_w = w, last_y = y + rows;
  Job j = {bufs[next_buf], w * rows * 2, !cont, 0, 0, (uint16_t)y};
  memcpy(&j.caset, win[0], 4);
  memcpy(&j.paset, win[1], 4);
  portENTER_CRITICAL(&q_mux);
  jobs[(q_head + q_count) % nbufs] = j;
  q_count++;
  kick();
  portEXIT_CRITICAL(&q_mux);
  next_buf = (next_buf + 1) % nbufs;
}

void hd_wait_idle() {
  for (int i = 0; i < nbufs; i++) take_free();
  for (int i = 0; i < nbufs; i++) xSemaphoreGive(free_sem);
  last_x = -1;  // the first band of the next frame always comes with window commands
}

static uint8_t cur_bright;  // the last brightness sent (re-sent after a Sleep Out or a reset)

void hd_set_brightness(uint8_t level) {  // the bus is free (between frames)
  cur_bright = level;
  own_cmd(0x51, level, 1);
}

void hd_panel_setup(bool on);
void hd_te_idle(bool on);

// Off: Display Off (0x28) and Sleep In (0x10). Display Off alone only blanks the picture — the panel goes on scanning
// at 60 Hz with its boosters and oscillator running (its TE keeps coming); Sleep In stops them (~0.1 mA, CO5300
// datasheet). On: Sleep Out (0x11), 5 ms, then the registers again (Sleep Out reloads the extended ones) and Display
// On; the boosters are up ~120 ms later. Between Sleep In and Sleep Out the panel wants 120 ms either way: a quick
// off-on waits here (in the frame task, between frames). The picture in the panel's memory stays. After Sleep In the
// panel wants 5 ms before any other command (both datasheets, 10h: its supplies and clocks settle)
static bool asleep;
static DRAM_ATTR volatile bool idle;  // the panel is in Idle Mode (0x39 sent last, not 0x38); te_isr reads it too
static uint32_t slp_ms;  // when Sleep In or Sleep Out was sent

void hd_set_power(bool on) {
  if (on == !asleep) return own_cmd(on ? 0x29 : 0x28, 0, 0);
  const uint32_t gone = millis() - slp_ms;
  if (gone < 120) delay(120 - gone);
  if (on) {
    own_cmd(0x11, 0, 0);
    delay(6);
    hd_panel_setup(true);
  } else {
    own_cmd(0x28, 0, 0);
    own_cmd(0x10, 0, 0);
    delay(6);
  }
  asleep = !on, slp_ms = millis();
}

int hd_mode() {  // for the power report: bit 0 — asleep (hd_set_power), bit 1 — Idle Mode (0x39 sent last, not 0x38)
  return (asleep ? 1 : 0) | (idle ? 2 : 0);
}

// ---------- Power lab (halo_powerlab.cpp): raw panel commands, all between frames (the bus is free) ----------
void hd_command(uint8_t cmd, int data) {  // data < 0 — no parameter
  if ((cmd == 0x38 || cmd == 0x39) && idle != (cmd == 0x39)) idle = cmd == 0x39, hd_te_idle(idle);
  own_cmd(cmd, data >= 0 ? (uint32_t)data : 0, data >= 0 ? 1 : 0);
}

// The registers hd_begin sets after Sleep Out, again: Sleep Out reloads the panel's extended registers (CO5300
// datasheet, 11h), a reset all of them. Then brightness, TE and display on (or off). The panel is then out of Idle
// Mode as well (seen by its TE: 60 a second again after a Sleep In and Sleep Out in Idle Mode)
void hd_panel_setup(bool on) {
  if (idle) idle = false, hd_te_idle(false);
  own_cmd(0xFE, 0x00, 1);
  own_cmd(0xC4, 0x80, 1);
  own_cmd(0x3A, 0x55, 1);
  own_cmd(0x53, 0x20, 1);
  own_cmd(0x63, 0xFF, 1);
  own_cmd(0x36, 0x00, 1);
  own_cmd(0x20, 0, 0);
  own_cmd(0x51, cur_bright, 1);
  own_cmd(0x58, 0x00, 1);
  own_cmd(0x35, 0x00, 1);
  own_cmd(on ? 0x29 : 0x28, 0, 0);
}

void hd_te_irq(bool on) {  // the TE interrupt (its 120 edges a second) on or off
  if (on) gpio_intr_enable((gpio_num_t)HALO_PIN_TE);
  else gpio_intr_disable((gpio_num_t)HALO_PIN_TE);
}

int hd_buffers() {
  return nbufs;
}

void hd_regs(char *out, int n) {
  if (dma_ch < 0) return (void)snprintf(out, n, "no dma");
  snprintf(out, n, "gdma ch%d: peri %lu, int raw %02lx ena %02lx, fifo %08lx, link %08lx, state %08lx; spi2 usr %d",
           dma_ch, (unsigned long)GDMA.channel[dma_ch].out.peri_sel.sel,
           (unsigned long)GDMA.channel[dma_ch].out.int_raw.val, (unsigned long)GDMA.channel[dma_ch].out.int_ena.val,
           (unsigned long)GDMA.channel[dma_ch].out.outfifo_status.val, (unsigned long)GDMA.channel[dma_ch].out.link.val,
           (unsigned long)GDMA.channel[dma_ch].out.state.val, (int)GPSPI2.cmd.usr);
  snprintf(out + strlen(out), n - strlen(out), "; stalls %lu", (unsigned long)stalls);
}

void hd_state(int *f, int *queued, int *free_bufs) {
  *f = fly, *queued = q_count, *free_bufs = free_sem ? (int)uxSemaphoreGetCount(free_sem) : -1;
}

// ---------- TE signal ----------
static DRAM_ATTR volatile uint32_t te_rise, te_period, te_count, te_blank = 616;
static DRAM_ATTR volatile TaskHandle_t te_waiter;
static portMUX_TYPE te_mux = portMUX_INITIALIZER_UNLOCKED;  // signal number and its time, as a pair (hd_te_snapshot)

static void IRAM_ATTR te_isr(void *) {
  const uint32_t now = (uint32_t)esp_timer_get_time();
  if ((REG_READ(GPIO_IN_REG) >> HALO_PIN_TE) & 1) {  // start of the pause between passes
    if (halo_trace_on) halo_trace_put(TR_TE, now, 0, 0);
    portENTER_CRITICAL_ISR(&te_mux);
    // The period is taken only between adjacent signals: after sleep or a panel pause the "period" would be as long as
    // the sleep, and the engine would stretch its pass to it (following the scan, it would wait for seconds). In
    // Idle Mode (Always On) the panel refreshes 15 times a second — 66.7 ms, which the 25 ms limit threw away, and
    // the engine went on with the 60 Hz period: there the limit is 100 ms. Only there: the panel finishes its frame
    // after the command out of Idle Mode, so one more 66.7 ms interval follows it — taken for the period, it made a
    // heavy frame begun at that TE crawl down the panel for 67 ms
    if (te_rise && now - te_rise < (idle ? 100000u : 25000u)) te_period = now - te_rise;
    te_rise = now;
    te_count++;
    portEXIT_CRITICAL_ISR(&te_mux);
    TaskHandle_t w = te_waiter;
    if (w) {
      BaseType_t woken = pdFALSE;
      vTaskNotifyGiveFromISR(w, &woken);
      if (woken) portYIELD_FROM_ISR();
    }
  } else {  // start of a pass over the rows
    if (now - te_rise < 2000) te_blank = now - te_rise;
    if (halo_trace_on) halo_trace_put(TR_SCAN, now, 0, 0);
  }
}

// Into Idle Mode and out of it. Out, the measured period would stay Idle Mode's (66.7 ms) until two TE at the normal
// rate have come: the frame that wakes the screen from Always On — a whole screen, sent behind the scan — crawled
// down the panel for 67 ms instead of 17. So the normal period is kept aside on the way in and put back on the way out
void hd_te_idle(bool on) {
  static uint32_t normal;
  portENTER_CRITICAL(&te_mux);
  if (on && te_period < 25000) normal = te_period;
  if (!on && normal) te_period = normal;
  portEXIT_CRITICAL(&te_mux);
}

// The waiter is recorded before the counter is checked: a signal arriving between the check and the sleep is not lost
bool hd_wait_te(uint32_t count, uint32_t timeout_ms) {
  te_waiter = xTaskGetCurrentTaskHandle();
  ulTaskNotifyTake(pdTRUE, 0);  // old notifications don't count — we look at the counter
  bool ok = true;
  while (ok && (int32_t)(te_count - count) < 0) ok = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(timeout_ms)) > 0;
  te_waiter = nullptr;
  return ok;
}

void hd_te_snapshot(uint32_t *count, uint32_t *rise) {
  portENTER_CRITICAL(&te_mux);
  *count = te_count, *rise = te_rise;
  portEXIT_CRITICAL(&te_mux);
}

uint32_t hd_te_count() {
  return te_count;
}
uint32_t hd_te_period() {
  return (uint32_t)esp_timer_get_time() - te_rise < 100000 ? te_period : 0;
}
uint32_t hd_te_rise() {
  return te_rise;
}
uint32_t hd_te_blank() {
  return te_blank;
}

// ---------- Start-up ----------
static void IRAM_ATTR cb_cs_low(spi_transaction_t *) {
  cs_low();
}
static void IRAM_ATTR cb_cs_high(spi_transaction_t *) {
  cs_high();
}

static spi_device_handle_t add_dev(uint32_t hz) {
  spi_device_interface_config_t c = {};
  c.command_bits = 8;
  c.address_bits = 24;
  c.mode = 0;
  c.clock_source = SPI_CLK_SRC_DEFAULT;
  c.clock_speed_hz = hz;
  c.spics_io_num = -1;  // we drive CS ourselves
  c.flags = SPI_DEVICE_HALFDUPLEX;
  c.queue_size = 1;
  c.pre_cb = cb_cs_low;
  c.post_cb = cb_cs_high;
  spi_device_handle_t h = nullptr;
  spi_bus_add_device(SPI2_HOST, &c, &h);
  return h;
}

// A transfer through the ESP-IDF driver (start-up only); shape ≥ 0 — remember its registers
static void idf_tx(spi_device_handle_t d, uint8_t cmd, const void *data, int bytes, bool quad, int shape = -1) {
  spi_transaction_t t = {};
  t.cmd = quad ? 0x32 : 0x02;
  t.addr = quad ? 0x003C00 : (uint32_t)cmd << 8;
  t.flags = quad ? SPI_TRANS_MODE_QIO : 0;
  if (bytes && bytes <= 4 && !quad) {
    t.flags |= SPI_TRANS_USE_TXDATA;
    memcpy(t.tx_data, data, bytes);
  } else {
    t.tx_buffer = bytes ? data : nullptr;  // no data — nullptr only, otherwise the driver refuses (and asserts)
  }
  t.length = bytes * 8;
  spi_device_polling_start(d, &t, portMAX_DELAY);
  if (shape >= 0) {
    spi_dev_t *hw = &GPSPI2;
    shapes[shape] = {hw->ctrl.val, hw->user.val, hw->user1.val, hw->user2.val, hw->misc.val};
  }
  spi_device_polling_end(d, portMAX_DELAY);
}

static void panel_cmd(uint8_t cmd, int data = -1) {
  const uint8_t d = data;
  idf_tx(dev_init, cmd, &d, data >= 0 ? 1 : 0, false);
}

bool hd_begin(uint32_t hz, int buffers, uint8_t brightness, int x_offset) {
  // A crash during sleep leaves the touch pin set to "wake on level" with its interrupt enabled — a reboot keeps that,
  // and the very first interrupt (their service is installed here) looped: a second crash in a row and safe mode with a
  // black screen (halo_power.cpp). So reset it first
  for (int p : {HALO_PIN_TP_INT, HALO_PIN_BOOT}) gpio_wakeup_disable((gpio_num_t)p), gpio_intr_disable((gpio_num_t)p);
  x_off = x_offset;
  gpio_set_direction((gpio_num_t)HALO_PIN_CS, GPIO_MODE_OUTPUT);
  gpio_set_level((gpio_num_t)HALO_PIN_CS, 1);

  spi_bus_config_t bus = {};
  bus.mosi_io_num = HALO_PIN_SD0;
  bus.miso_io_num = HALO_PIN_SD1;
  bus.quadwp_io_num = HALO_PIN_SD2;
  bus.quadhd_io_num = HALO_PIN_SD3;
  bus.sclk_io_num = HALO_PIN_SCLK;
  bus.data4_io_num = bus.data5_io_num = bus.data6_io_num = bus.data7_io_num = -1;
  bus.max_transfer_sz = MAX_PX * 2;
  bus.flags = SPICOMMON_BUSFLAG_MASTER | SPICOMMON_BUSFLAG_GPIO_PINS | SPICOMMON_BUSFLAG_QUAD;
  hc_stage(1);
  if (spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO) != ESP_OK) {
    LOG("display: SPI bus init failed\n");
    return false;
  }
  dev_init = add_dev(40000000);  // panel power-on — at the datasheet clock
  dev_fast = add_dev(hz);
  if (!dev_init || !dev_fast) return false;

  hc_stage(2);
  // Power-on (the reset has already been done by the expander; the sequence is Waveshare's: BSP 2.0.3, the same for
  // both panels)
  panel_cmd(0x01);  // Software Reset
  delay(80);
  panel_cmd(0x11);  // Sleep Out
  delay(120);
  panel_cmd(0xFE, 0x00);
  panel_cmd(0xC4, 0x80);  // SPI mode control
  panel_cmd(0x3A, 0x55);  // 16 bits per pixel
  panel_cmd(0x53, 0x20);  // brightness is controlled by command 0x51
  panel_cmd(0x63, 0xFF);  // HBM brightness
  panel_cmd(0x36, 0x00);  // MADCTL: no rotation, RGB
  panel_cmd(0x20);        // no inversion

  // Buffers and the first pixel transfer through the driver — a black screen, and along the way the registers of the
  // transfer kinds
  nbufs = constrain(buffers, 2, MAX_BUFS);
  for (int i = 0; i < nbufs; i++) {
    bufs[i] = (uint16_t *)heap_caps_aligned_alloc(16, MAX_PX * 2, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!bufs[i]) {
      LOG("display: no DMA memory\n");
      return false;
    }
    memset(bufs[i], 0, MAX_PX * 2);
  }
  const uint8_t caset[4] = {(uint8_t)(x_off >> 8), (uint8_t)x_off, (uint8_t)((x_off + HALO_W - 1) >> 8),
                            (uint8_t)(x_off + HALO_W - 1)};
  const uint8_t paset[4] = {0, 0, (uint8_t)((HALO_H - 1) >> 8), (uint8_t)(HALO_H - 1)};
  idf_tx(dev_fast, 0x2A, caset, 4, false, SHAPE_CMD4);
  idf_tx(dev_fast, 0x2B, paset, 4, false);
  idf_tx(dev_fast, 0x2C, nullptr, 0, false, SHAPE_CMD0);
  for (int y = 0; y < HALO_H; y += HALO_ROWS)
    idf_tx(dev_fast, 0, bufs[0], min(HALO_ROWS, HALO_H - y) * HALO_W * 2, true, SHAPE_PX);

  cur_bright = brightness;

  hc_stage(3);
  // The GDMA channel the driver connected to SPI2, and our own "all sent" interrupt
  for (int ch = 0; ch < SOC_GDMA_PAIRS_PER_GROUP; ch++)
    if (GDMA.channel[ch].out.peri_sel.sel == SOC_GDMA_TRIG_PERIPH_SPI2) dma_ch = ch;
  if (dma_ch < 0 || esp_intr_alloc(ETS_DMA_OUT_CH0_INTR_SOURCE + dma_ch, ESP_INTR_FLAG_IRAM, dma_isr, nullptr,
                                   &dma_intr) != ESP_OK) {
    LOG("display: no DMA interrupt\n");
    return false;
  }
  gdma_ll_tx_enable_interrupt(&GDMA, dma_ch, GDMA_LL_EVENT_TX_TOTAL_EOF, true);
  free_sem = xSemaphoreCreateCounting(nbufs, nbufs);
  spi_device_acquire_bus(dev_fast, portMAX_DELAY);  // the bus is ours for good: the driver no longer touches it

  own_cmd(0x29, 0, 0);           // Display On — already black
  own_cmd(0x51, brightness, 1);  // brightness
  own_cmd(0x58, 0x00, 1);        // no "contrast enhancement"
  own_cmd(0x35, 0x00, 1);        // TE: the line goes high in the pause between passes

  gpio_config_t te = {};
  te.pin_bit_mask = 1ull << HALO_PIN_TE;
  te.mode = GPIO_MODE_INPUT;
  te.intr_type = GPIO_INTR_ANYEDGE;
  gpio_config(&te);
  gpio_install_isr_service(ESP_INTR_FLAG_IRAM);  // already installed — no harm
  gpio_isr_handler_add((gpio_num_t)HALO_PIN_TE, te_isr, nullptr);
  LOG("display: %s ok, %dx%d, column offset %d, bus %lu MHz, %d DMA buffers, DMA channel %d\n",
      x_off ? "CO5300" : "SH8601", HALO_W, HALO_H, x_off, (unsigned long)(hz / 1000000), nbufs, dma_ch);
  return true;
}
