// The Halo frame engine: on the TE signal it draws and sends only the bands of rows that have changes.
//
//   frame task (core 1)                                helper (core 0)
//     waits for TE
//     changes from the last update → bands with changes
//     for each: a buffer (waits on a semaphore) ───→   right part (if the band is wide): black background + draw
//               left part: black background + draw
//               waits for the helper ←───              done
//               into the DMA queue (doesn't wait)
//     waits until everything has gone out
//     update(dt) — the next frame; no changes — the next frame is not drawn at all
//
// In a band, not the whole screen width is redrawn and sent, only the columns with changes (the union over the band).
//
// No tearing (the display itself scans its memory top to bottom 60 times a second, ~34 us per row; a scan starts as
// the TE pause ends). The rows of one frame must land in the same scan, and there are two modes:
//   * ahead of the scan — a light frame: we write right after TE, and every band gets there before the scan reaches
//     it (the top row has 0.6 ms, the bottom one 16 ms). The latency from computing to the screen is lower;
//   * behind the scan — a heavy frame: a band is sent only once the current scan has passed it, and the next scan
//     shows the whole frame. Each band has almost the whole 16.6 ms period, but the frame is on screen a scan later.
// Which one to pick goes by an estimate: drawing the bands (from past frames) and the bus queue against each band's
// "ahead" deadline.
//
// Even motion steps (like Choreographer in Android: frame time comes from the display's signal, not from when it was
// computed):
//   * animation time is the moment the screen shows the frame: before update we decide which TE the frame starts at
//     and whether it goes behind the scan, and take the start of that scan. We used to take the time of update
//     itself — it wanders with the frame's cost (a light frame was done 2 ms after TE, a heavy one 10 ms after), and
//     the motion step on screen wandered the same way;
//   * the mode does not change in the middle of a motion: switching "ahead → behind" shows the previous frame twice,
//     the reverse (two frames in one scan) never shows one. Once we have gone behind, we stay behind until the motion
//     stops (a frame with no changes) or frames have long been light with room to spare; then back to "ahead", and so
//     that two frames don't land in one scan, the new one waits for the next TE (it is the same scan it would have
//     had going behind — nothing is lost).
// HaloWatch measurement (the card list, a fling): there were 10 mode switches in 80 frames — 6 frames shown
// twice, 6 never, the motion step wandered by up to 14 ms (tools/trace.py: "frames on screen").
#include "halo_internal.h"

#pragma GCC optimize("O3", "fast-math")

__thread HaloBand hb;
uint32_t hf_finger_t;

static HaloConfig cfg;
static HaloUpdate m_update;
static HaloDraw m_draw;

// ---------- What has changed: per band, a span of columns ----------
static int16_t dmg_x0[HALO_BANDS], dmg_x1[HALO_BANDS];  // x1 < x0 — the band is clean
static portMUX_TYPE dmg_mux = portMUX_INITIALIZER_UNLOCKED;
// The visible part of the screen in a band (even to odd column): on the rectangular panel it is the whole row (the
// pixels in the rounded corners are not visible, but there are so few of them that drawing them is cheaper than
// working them out)
static int16_t chord_x0[HALO_BANDS], chord_x1[HALO_BANDS];

static void chords() {
  for (int b = 0; b < HALO_BANDS; b++) {
    chord_x0[b] = 0, chord_x1[b] = (HALO_W - 1) | 1;
    dmg_x0[b] = HALO_W, dmg_x1[b] = -1;
  }
}

void halo_damage(int x0, int y0, int x1, int y1) {
  x0 = max(x0, 0), y0 = max(y0, 0), x1 = min(x1, HALO_W - 1), y1 = min(y1, HALO_H - 1);
  if (x0 > x1 || y0 > y1) return;
  portENTER_CRITICAL(&dmg_mux);
  for (int b = y0 / HALO_ROWS; b <= y1 / HALO_ROWS; b++) {
    if (x0 < dmg_x0[b]) dmg_x0[b] = x0;
    if (x1 > dmg_x1[b]) dmg_x1[b] = x1;
  }
  portEXIT_CRITICAL(&dmg_mux);
}

void halo_damage_f(float x0, float y0, float x1, float y1) {
  halo_damage(halo_floor(x0) - 1, halo_floor(y0) - 1, halo_floor(x1) + 2, halo_floor(y1) + 2);
}

void halo_damage_all() {
  halo_damage(0, 0, HALO_W - 1, HALO_H - 1);
}

// ---------- Animation time ----------
static uint64_t m_clock;
static volatile bool vt_paused, vt_fixed;
static volatile int vt_steps;
static volatile float slowmo = 1;

uint32_t halo_us() {
  return (uint32_t)m_clock;
}
uint32_t halo_ms() {
  return (uint32_t)(m_clock / 1000);
}

// ---------- Frame recording (rec): as in AmoledMotion, but a frame is the changes over the previous one ----------
// Records (of even length): 'F' 0 number(2) TE(4) start_us(4) clock_us(4) 0(4); 'S' 0 number(2) y(2) x0(2)
// pixels(2) words(2) words…; 'E' 0 number(2) frame_us(4) missed_TE(2) 0(2). Compression: a word with bit 0x8000 —
// that many black pixels, otherwise — that many pixels follow. On the Mac a frame is assembled over the previous one
static uint8_t *rec_pool[2];
static uint32_t rec_cap, rec_len[2];
static volatile int rec_left;
static volatile bool rec_half, rec_cur, rec_over, rec_first;
static uint16_t rec_no;

static void rec_put(int pool, char kind, const uint32_t *v, int n32, uint16_t extra) {
  uint8_t *h = rec_pool[pool] + rec_len[pool];
  h[0] = kind, h[1] = 0;
  memcpy(h + 2, &rec_no, 2);
  memcpy(h + 4, v, n32 * 4);
  memcpy(h + 4 + n32 * 4, &extra, 2);
  h[6 + n32 * 4] = h[7 + n32 * 4] = 0;
  rec_len[pool] += 8 + n32 * 4;
}

static void __attribute__((noinline, noclone)) rec_band(int pool) {  // in flash: needed only while recording
  const int step = rec_half ? 2 : 1;
  const int n = (hb.x1 - hb.x0) / step + 1;
  if (n <= 0) return;
  for (int r = 0; r < hb.rows; r++) {
    const int y = hb.y + r;
    if (rec_half && (y & 1)) continue;
    if (rec_len[pool] + 12 + n * 3 + 8 > rec_cap) {
      rec_over = true;
      return;
    }
    uint16_t *h = (uint16_t *)(rec_pool[pool] + rec_len[pool]);
    uint16_t *o = h + 6;
    const uint16_t *src = hb.buf + r * hb.w + (hb.x0 - hb.bx);
    for (int i = 0; i < n;) {
      int j = i;
      if (!src[i * step]) {
        while (j < n && !src[j * step] && j - i < 0x7FFF) j++;
        *o++ = 0x8000 | (j - i);
      } else {
        uint16_t *cnt = o++;
        while (j < n && src[j * step] && j - i < 0x7FFF) *o++ = src[j * step], j++;
        *cnt = j - i;
      }
      i = j;
    }
    const int words = o - (h + 6);
    h[0] = 'S', h[1] = rec_no, h[2] = y, h[3] = hb.x0, h[4] = n, h[5] = words;
    rec_len[pool] += 12 + words * 2;
  }
}

static void cmd_rec(const char *a) {
  if (!strncmp(a, "dump", 4)) {
    rec_left = 0;
    delay(40);
    if (!rec_pool[0] || !rec_pool[1]) rec_len[0] = rec_len[1] = 0;
    uint32_t sum = 0;
    for (int p = 0; p < 2; p++)
      for (uint32_t i = 0; i < rec_len[p]; i++) sum += rec_pool[p][i];
    halo_serial_binary(true);
    // 6th field 1: frames are changes over the previous one (record.py assembles them one after another)
    Serial.printf("REC %lu %lu %d %u %d 1\n", (unsigned long)rec_len[0], (unsigned long)rec_len[1], rec_half ? 2 : 1,
                  (unsigned)rec_no, HALO_W);
    for (int p = 0; p < 2; p++)
      for (uint32_t off = 0; off < rec_len[p];) off += Serial.write(rec_pool[p] + off, min<uint32_t>(rec_len[p] - off, 4096));
    Serial.printf("\nREC END %lu\n", (unsigned long)sum);
    halo_serial_binary(false);
    return;
  }
  if (!strncmp(a, "free", 4)) {
    rec_left = 0;
    delay(40);
    for (auto &p : rec_pool) free(p), p = nullptr;
    rec_cap = rec_len[0] = rec_len[1] = rec_no = 0;
    return;
  }
  int n = 0;
  float mb = 0;
  char mode[8] = "half";
  if (sscanf(a, "%d %7s %f", &n, mode, &mb) < 1 || n <= 0) {
    Serial.println("rec N [half|full] [MB] | rec dump | rec free");
    return;
  }
  rec_left = 0;
  delay(40);
  const uint32_t free_ps = heap_caps_get_free_size(MALLOC_CAP_SPIRAM) + rec_cap * 2;
  uint32_t total = mb > 0 ? (uint32_t)(mb * 1048576) : 4u << 20;
  total = min<uint32_t>(total, free_ps > (3u << 19) ? free_ps - (3u << 19) : 0) & ~15u;
  if (total / 2 != rec_cap) {
    for (auto &p : rec_pool) free(p), p = nullptr;
    rec_cap = total / 2;
    for (auto &p : rec_pool) p = (uint8_t *)heap_caps_malloc(rec_cap, MALLOC_CAP_SPIRAM);
    if (!rec_pool[0] || !rec_pool[1]) {
      for (auto &p : rec_pool) free(p), p = nullptr;
      rec_cap = 0;
      LOG("rec: no memory\n");
      return;
    }
  }
  rec_len[0] = rec_len[1] = 0;
  rec_no = 0;
  rec_over = false;
  rec_half = strcmp(mode, "full") != 0;
  rec_first = true;
  rec_left = n;
  halo_damage_all();  // the first frame of a recording is whole, after that — changes
  LOG("rec: %d frames, %s, %lu KB\n", n, rec_half ? "half" : "full", (unsigned long)(rec_cap * 2 / 1024));
}

// ---------- Helper on core 0 ----------
static SemaphoreHandle_t half_go, half_done;
static volatile int job_y, job_rows, job_x0, job_x1, job_bx, job_w;
static uint16_t *volatile job_buf;
static volatile uint32_t job_us;

static void clear_part() {  // black background for this core's part of the band
  const uint32_t c0 = hp_on ? esp_cpu_get_cycle_count() : 0;
  for (int r = 0; r < hb.rows; r++) memset(hb.buf + r * hb.w + (hb.x0 - hb.bx), 0, (hb.x1 - hb.x0 + 1) * 2);
  if (hp_on) hp_cyc[xPortGetCoreID()][HP_CLEAR] += esp_cpu_get_cycle_count() - c0;
}

static void helper_task(void *) {
  for (;;) {
    xSemaphoreTake(half_go, portMAX_DELAY);
    const uint32_t t0 = trace_now();
    hb = {job_buf, job_y, job_rows, job_x0, job_x1, job_bx, job_w};
    clear_part();
    m_draw();
    if (rec_cur) rec_band(0);
    job_us = trace_now() - t0;
    trace_span(TR_BAND, t0, job_y / HALO_ROWS, t0 + job_us);
    xSemaphoreGive(half_done);
  }
}

// ---------- Screenshot and benchmark: the whole frame by one core into memory ----------
static uint16_t *volatile shot_buf;
static volatile bool shot_req, shot_ready, bench_ring_req;

static void render_full(uint16_t *dst, bool swap) {  // dst — HALO_W × HALO_H in PSRAM
  // The band is in internal memory, as for a real frame: otherwise the bench measurement lies (PSRAM writes are slow)
  static uint16_t *tmp = (uint16_t *)heap_caps_malloc(HALO_ROWS * HALO_W * 2, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!tmp) return;
  const HaloBand saved = hb;
  for (int y = 0; y < HALO_H; y += HALO_ROWS) {
    hb = {tmp, y, min(HALO_ROWS, HALO_H - y), 0, HALO_W - 1, 0, HALO_W};
    clear_part();
    m_draw();
    if (!dst) continue;
    for (int i = 0; i < hb.rows * HALO_W; i++) dst[y * HALO_W + i] = swap ? __builtin_bswap16(tmp[i]) : tmp[i];
  }
  hb = saved;
}

// ---------- Frame task ----------
struct Stats {
  uint32_t ticks, drawn, bands, px, sum_us, max_us, missed, update_us, update_max, chased, late;
};
static Stats stats, report;
static uint32_t hp_report[2][HP_PARTS];
static volatile bool report_ready;
static volatile int bright_req = -1, power_req = -1, idle_req = -1;

// ---------- CPU clock: full speed while frames are drawn, 80 MHz while nothing moves ----------
// The prebuilt Arduino core has ESP-IDF power management compiled out (no DFS, no automatic light sleep), so the
// engine scales the clock itself. Idle at 240 MHz the ESP32-S3 draws ~11 mA more than at 80 (datasheet, WAITI), and a
// still screen only runs update once a frame (~0.2 ms at 240 MHz, ~0.6 ms at 80). After CPU_IDLE_FRAMES frames with
// nothing to draw — 80 MHz; a frame with something to draw goes back to full speed before its first band (the switch
// takes microseconds). APB stays at 80 MHz either way: SPI, I2C, I2S and USB are not affected. halo_cpu_scaling(false)
// (the power lab's power cpu N) leaves the clock alone
#define CPU_IDLE_FRAMES 30
static volatile bool cpu_scaling = true;
static uint32_t cpu_fast;  // MHz at start
static int idle_frames;

void hf_cpu(bool fast) {
  if (!cpu_scaling || !cpu_fast) return;
  const uint32_t want = fast ? cpu_fast : 80;
  if (getCpuFrequencyMhz() != want) setCpuFrequencyMhz(want);
}

void halo_cpu_scaling(bool on) {
  cpu_scaling = on, idle_frames = 0;
  if (on) hf_cpu(true);
}
static volatile bool disp_on = true, boot_cmd;
static int16_t split[HALO_BANDS];
// When the band was last split (frame number): an old split point belongs to another picture (the screen stood still,
// then changed completely: the first frame of the Settings transition — right core 18 ms, left 6), so start from the
// middle
static uint32_t split_seq[HALO_BANDS], frame_seq;
// How long each band took to draw in past frames, us: the middle with the rings and digits costs several times more
// than the edges — going by the average, the choice was wrong. Drawing only: the estimate works out the buffer wait
// (the bus queue) itself — behind the scan there is none, and at that cost an "ahead" frame looked lighter than it is
static float band_cost[HALO_BANDS];
static float us_per_px;  // sending a pixel over the bus: QSPI — 4 bits per clock, 2 bytes per pixel

// Will the frame make it ahead of the scan: every band must go out on the bus before the scan reaches it. A band waits
// for a free buffer (drawing runs ahead of the bus by at most as many bands as there are buffers), is drawn (cost from
// past frames × k) and queues for the bus. start — how many us have passed from TE to the start of the frame
static bool fits_ahead(const int16_t *fx0, const int16_t *fx1, float start, float blank, float row_us, float k) {
  const int nb = hd_buffers();
  float draw = start + 100, bus = draw, ends[4] = {};  // ends — when the buffer of each of the last bands frees up
  int n = 0;
  for (int b = 0; b < HALO_BANDS; b++) {
    if (fx0[b] > fx1[b]) continue;
    const int x0 = max(fx0[b] & ~1, (int)chord_x0[b]), x1 = min(fx1[b] | 1, (int)chord_x1[b]);
    if (x0 > x1) continue;
    if (n >= nb) draw = fmaxf(draw, ends[n % nb]);
    draw += band_cost[b] * k + 20;
    const float go = fmaxf(draw, bus);
    if (go + 250 > blank + b * HALO_ROWS * row_us) return false;
    bus = go + (x1 - x0 + 1) * min(HALO_ROWS, HALO_H - b * HALO_ROWS) * us_per_px + 10;
    ends[n++ % nb] = bus;
  }
  return true;
}

// Wait until moment t (us): a long wait — sleep, the remainder — spin. A wait of more than max_us (the caller's
// refresh period: no band waits longer for the scan) can only come from a stale or wrapped time, and is not waited
// for at all
static void wait_until(uint32_t t, uint32_t max_us) {
  int32_t left = (int32_t)(t - trace_now());
  if (left > (int32_t)max_us) return;
  if (left > 2500) vTaskDelay(pdMS_TO_TICKS(left / 1000 - 1));
  while ((int32_t)(t - trace_now()) > 0) {
  }
}

static void bench_ring();

// ---------- Power lab (halo_powerlab.cpp): test states of the engine ----------
static volatile int lab_fill = -1, lab_bright = -1, lab_bright_sent = -1, sketch_bright = 180;
static volatile bool lab_frames_off;
static void (*volatile lab_job_fn)();
static volatile bool lab_job_done;
static TaskHandle_t frame_handle;
static volatile uint32_t lab_ticks, lab_drawn;

static void lab_run_job() {
  void (*const j)() = lab_job_fn;
  if (!j) return;
  lab_job_fn = nullptr;
  j();
  lab_job_done = true;
}

static void lab_fill_band() {  // the band in one colour (display byte order)
  const uint16_t c = __builtin_bswap16((uint16_t)lab_fill);
  for (int r = 0; r < hb.rows; r++) {
    uint16_t *p = hb.buf + r * hb.w + (hb.x0 - hb.bx);
    for (int i = 0, n = hb.x1 - hb.x0 + 1; i < n; i++) p[i] = c;
  }
}

static void frame_task(void *) {
  cpu_fast = getCpuFrequencyMhz();
  for (auto &c : band_cost) c = 300;
  us_per_px = 4e6f / cfg.bus_hz;
  chords();
  halo_damage_all();
  halo_subpixel = false;
  m_update(1.0f / 60);
  uint32_t report_at = millis() + cfg.report_ms;
  bool frame_new = true;
  uint32_t frame_clock = 0;
  // The plan for the next frame (decided before update): which TE to start at, whether to go behind the scan, which
  // scan will show it and when. Scan s is the one that starts after TE number s
  uint32_t plan_te = hd_te_count() + 1, plan_show = plan_te, show_t = trace_now(), last_show = 0;
  bool plan_chase = false, sticky = false;
  bool lit = true;  // the panel is on (hd_set_power): while it is off nothing is drawn
  int roomy = 0;  // how many frames in a row, going behind, would easily have made it ahead
  float lead_avg = 16000;  // from computing a frame to showing it, us, on average
  for (;;) {
    if (lab_frames_off) {  // power lab: no frames and no TE interrupts — a wake-up a second (or when asked)
      hd_te_irq(false);
      while (lab_frames_off) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
        lab_run_job();
        hp_nap_poll();
      }
      hd_te_irq(true);
      plan_te = hd_te_count() + 1, plan_chase = sticky = false, roomy = 0;
      halo_damage_all();
    }
    // Wait for our TE; if it already came while the previous frame was drawing (heavy, behind the scan) — start at once
    // The wait is a period and a half, 50 ms at least: in the panel's Idle Mode (Always On) TE comes 15 times a second,
    // and a fixed 50 ms ran out before every one of them — two ticks per refresh, one of them out of step with the scan
    hd_wait_te(plan_te, max((uint32_t)50, hd_te_period() * 3 / 2000));
    const uint32_t te = hd_te_count();
    if (!stats.ticks && !report.ticks) hc_stage(6);  // first frame
    stats.ticks++, lab_ticks++;
    lab_run_job();
    if (lab_bright >= 0) {  // power lab holds the brightness; let go — the sketch's again
      if (lab_bright != lab_bright_sent) lab_bright_sent = lab_bright, hd_set_brightness(lab_bright);
      bright_req = -1;
    } else if (lab_bright_sent >= 0) {
      lab_bright_sent = -1, bright_req = -1;
      hd_set_brightness(sketch_bright);
    }
    if (bright_req >= 0) hd_set_brightness(bright_req), bright_req = -1;
    if (power_req >= 0) {
      lit = power_req, power_req = -1;
      hd_set_power(lit);
      if (lit) halo_damage_all();  // nothing was drawn while it was off: the whole picture again
    }
    if (idle_req >= 0) hd_command(idle_req ? 0x39 : 0x38), idle_req = -1;

    int16_t fx0[HALO_BANDS], fx1[HALO_BANDS];
    bool work = false;
    portENTER_CRITICAL(&dmg_mux);
    memcpy(fx0, dmg_x0, sizeof(fx0));
    memcpy(fx1, dmg_x1, sizeof(fx1));
    for (int b = 0; b < HALO_BANDS; b++) work |= dmg_x0[b] <= dmg_x1[b], dmg_x0[b] = HALO_W, dmg_x1[b] = -1;
    portEXIT_CRITICAL(&dmg_mux);
    // The panel is off (asleep): its changes are dropped — switching it on redraws everything. It used to go on
    // drawing into the sleeping panel's memory: music playing with the screen off kept the CPU at 240 MHz for 17
    // frames a second that nobody saw
    if (!lit && work) {
      work = false;
      for (int b = 0; b < HALO_BANDS; b++) fx0[b] = HALO_W, fx1[b] = -1;
    }
    if (work) idle_frames = 0, hf_cpu(true);  // something to draw — full speed before the first band
    else if (++idle_frames == CPU_IDLE_FRAMES) hf_cpu(false);

    const uint32_t t0 = trace_now();
    int bands = 0, px = 0;
    // Ahead of the scan or behind it: as the plan decided, but if the frame won't make it ahead — behind (else tearing)
    // Behind — only while TE is coming (te_per): a panel that is asleep or silent has no scan to follow, and the time
    // of its last TE is stale. 35.8 minutes after the panel went quiet "now − TE" wrapped, the frame came out as
    // "behind the scan" and its first band waited for a moment up to 35.8 minutes away, the frame task dead meanwhile
    const uint32_t te_per = hd_te_period();
    const uint32_t te_t = hd_te_rise(), blank = hd_te_blank(), period = te_per ? te_per : 16650;
    const float row_us = (float)(period - blank) / HALO_H;
    const uint32_t scan = te_t + blank;  // start of the scan after this TE
    const bool chase = te_per && (plan_chase || !fits_ahead(fx0, fx1, t0 - te_t, blank, row_us, 1.15f));
    const bool light = chase && fits_ahead(fx0, fx1, 0, blank, row_us, 1.5f);  // would make it ahead with room to spare
    rec_cur = rec_left > 0 && (frame_new || rec_first) && !rec_over && rec_len[1] + 64 < rec_cap;
    frame_seq++;
    for (int b = 0; b < HALO_BANDS; b++) {
      if (fx0[b] > fx1[b]) continue;
      const int x0 = max(fx0[b] & ~1, (int)chord_x0[b]), x1 = min(fx1[b] | 1, (int)chord_x1[b]);
      if (x0 > x1) continue;
      if (!bands && rec_cur) {
        const uint32_t v[3] = {te, t0, frame_clock};
        rec_put(1, 'F', v, 3, 0);
        rec_first = false;
      }
      const int y = b * HALO_ROWS, rows = min(HALO_ROWS, HALO_H - y), w = x1 - x0 + 1;
      uint16_t *buf = hd_buffer();
      const uint32_t c0 = trace_now();
      if (cfg.two_cores && w >= 160 && lab_fill < 0) {  // a wide band is halved; the split goes where there is less work
        const bool fresh = frame_seq - split_seq[b] <= 3;  // was split in one of the last 3 frames
        int sx = fresh && split[b] > x0 + 32 && split[b] < x1 - 32 ? split[b] : ((x0 + x1) / 2) & ~1;
        job_buf = buf, job_y = y, job_rows = rows, job_x0 = sx, job_x1 = x1, job_bx = x0, job_w = w;
        xSemaphoreGive(half_go);
        hb = {buf, y, rows, x0, sx - 1, x0, w};
        clear_part();
        m_draw();
        if (rec_cur) rec_band(1);
        const uint32_t c1 = trace_now();
        trace_span(TR_BAND, c0, b, c1);
        xSemaphoreTake(half_done, portMAX_DELAY);
        const uint32_t c2 = trace_now();
        if (c2 - c1 >= 5) trace_span(TR_WAIT_HALF, c1, b, c2);
        const int left = c1 - c0, right = job_us, tot = left + right;
        const int step = tot > 0 ? constrain((int)((left - right) * (float)w / (2.0f * tot)), -64, 64) : 0;
        split[b] = constrain(sx - step, x0 + 32, x1 - 32) & ~1, split_seq[b] = frame_seq;
      } else {
        hb = {buf, y, rows, x0, x1, x0, w};
        if (lab_fill >= 0) {
          lab_fill_band();
        } else {
          clear_part();
          m_draw();
        }
        if (rec_cur) rec_band(1);
        trace_span(TR_BAND, c0, b);
      }
      band_cost[b] = band_cost[b] * 0.5f + 0.5f * (float)(trace_now() - c0);
      // The current scan has passed the band
      if (chase) wait_until(scan + (uint32_t)((y + rows) * row_us) + 40, period + 1000);
      hd_send(x0, y, w, rows);
      bands++, px += w * rows;
    }
    uint32_t frame_us = 0, missed = 0;
    if (bands) {
      const uint32_t f0 = trace_now();
      hd_wait_idle();
      trace_span(TR_FINISH, f0);
      frame_us = trace_now() - t0;
      missed = (int32_t)(te - plan_te) > 0 ? te - plan_te : 0;  // the frame started later than its TE
      trace_span(TR_FRAME, t0, min(missed, (uint32_t)255) | (chase ? 256 : 0), t0 + frame_us);
      stats.drawn++, lab_drawn++, stats.bands += bands, stats.px += px, stats.sum_us += frame_us, stats.missed += missed;
      stats.chased += chase;
      stats.max_us = max(stats.max_us, frame_us);
      // Shown by a different scan than the one its time was computed for: it didn't make it ahead (the previous frame
      // shown twice) or started late
      last_show = te + chase;
      stats.late += last_show != plan_show;
      // Behind the scan — until the motion ends; back ahead — only after half a second of light frames in a row
      roomy = light ? roomy + 1 : 0;
      sticky = chase && roomy < 30;
    } else {
      sticky = false, roomy = 0;  // nothing is moving — the mode can be switched unnoticed
    }
    if (rec_cur && bands) {
      if (!rec_over) {
        const uint32_t v[1] = {frame_us};
        rec_put(1, 'E', v, 1, missed);
        rec_no++;
      }
      if (rec_over || --rec_left <= 0) {
        if (rec_over) LOG("rec: memory is full after %u frames\n", (unsigned)rec_no);
        rec_left = 0;
      }
    }
    rec_cur = false;
    hp_frame_end();  // the sketch asked to sleep (halo_sleep) — here: the frame is already on screen, the bus is free
    hp_nap_poll();   // power lab: a nap asked for from the serial port

    // The plan for the next frame: start at the nearest TE (already came — at once), the mode — as now. Two frames are
    // never put into one scan: after "behind", an "ahead" frame waits for one more TE
    const uint32_t p0 = trace_now();
    uint32_t te_now, te_now_t;
    hd_te_snapshot(&te_now, &te_now_t);
    plan_chase = sticky;
    plan_te = te_now != te ? te_now : te_now + 1;
    if ((int32_t)(plan_te + plan_chase - last_show) <= 0) plan_te = last_show + 1 - plan_chase;
    plan_show = plan_te + plan_chase;
    // Animation time is the start of the scan that will show the frame. No TE signal (the panel is silent) — the
    // board's clock, as before
    const uint32_t next_per = hd_te_period(), show_prev = show_t;
    show_t = next_per ? te_now_t + (plan_show - te_now) * next_per + hd_te_blank() : p0;
    trace_mark(TR_CLOCK, (uint16_t)constrain((int32_t)(show_t - p0), 0, 65535), plan_chase);
    // The finger is taken (the average "compute → show" + 8 ms) before the frame is shown: the step is as even as the
    // frames', and almost always falls between two touch reports (they come every ~10 ms, not in step with the
    // screen). The average, not the current value: otherwise the step would wander with the frame's cost
    // Only while the panel refreshes at its normal rate: in Always On's Idle Mode (15 Hz) every tick is ~67 ms ahead,
    // the average crept up to 50 ms, and for a second after waking the finger was taken ~34 ms too early
    if (next_per && next_per < 25000) lead_avg += (constrain((int32_t)(show_t - p0), 0, 50000) - lead_avg) * 0.05f;
    hf_finger_t = show_t - (uint32_t)(lead_avg + 8000);
    // Virtual time — while paused, only by steps (exactly 1/60 s)
    float dt = constrain((int32_t)(show_t - show_prev) / 1e6f, 0.001f, 0.1f);
    frame_new = !vt_paused || vt_steps > 0;
    if (vt_paused && frame_new) vt_steps--, trace_mark(TR_STEP, vt_steps);
    if (vt_paused || vt_fixed) dt = 1.0f / 60;
    if (frame_new) {
      m_clock += (uint32_t)(dt * 1e6f + 0.5f);
      frame_clock = (uint32_t)m_clock;
      halo_subpixel = false;  // reset every frame: whoever needs it sets it in update
      m_update(vt_paused || vt_fixed ? dt : dt * slowmo);
      const uint32_t u = trace_now() - p0;
      trace_span(TR_PREPARE, p0, 0, p0 + u);
      stats.update_us += u, stats.update_max = max(stats.update_max, u);
    }
    if (shot_req) {
      render_full(shot_buf, true);
      shot_req = false, shot_ready = true;
    }
    if (bench_ring_req) bench_ring(), bench_ring_req = false;
    if (cfg.report_ms && (int32_t)(millis() - report_at) >= 0) {
      // After sleep the clock jumps ahead: don't catch up on the missed lines (that would be a line per frame)
      report_at = (int32_t)(millis() - report_at) >= cfg.report_ms ? millis() + cfg.report_ms : report_at + cfg.report_ms;
      if (!report_ready) {
        report = stats, report_ready = true;
        memcpy(hp_report, hp_cyc, sizeof(hp_report));
      }
      stats = {};
      memset(hp_cyc, 0, sizeof(hp_cyc));
    }
    halo_trace_pump();
  }
}

// ---------- Commands ----------
static void cmd_shot(const char *) {
  if (!shot_buf) shot_buf = (uint16_t *)heap_caps_malloc(HALO_W * HALO_H * 2, MALLOC_CAP_SPIRAM);
  if (!shot_buf) return;
  shot_ready = false, shot_req = true;
  const uint32_t t0 = millis();
  while (!shot_ready && millis() - t0 < 1000) delay(2);
  if (shot_ready) hc_send_image(shot_buf, HALO_W, HALO_H);
  else shot_req = false, LOG("shot: no frame in 1 s (power frames off?)\n");  // not a second later, into nowhere
}

// Benchmarks run at full speed whatever the engine's scaling does meanwhile (nothing moving, it has the CPU at 80 MHz:
// bench read 4.5 ms for a 3.3 ms frame), and leave the clock as they found it. bench_fast returns what bench_back needs
static uint32_t bench_fast() {
  const uint32_t was = getCpuFrequencyMhz() | (cpu_scaling ? 1u << 31 : 0);
  cpu_scaling = false;
  if (cpu_fast && getCpuFrequencyMhz() != cpu_fast) setCpuFrequencyMhz(cpu_fast);
  return was;
}

static void bench_back(uint32_t was) {
  if (was >> 31) halo_cpu_scaling(true);
  else if (getCpuFrequencyMhz() != was) setCpuFrequencyMhz(was);
}

// bench ring — one ring (r 100, thickness 20) into an internal band in several variants: cycles per ring pixel
static void bench_ring() {
  static uint16_t *tmp = (uint16_t *)heap_caps_malloc(HALO_ROWS * HALO_W * 2, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  const HaloBand saved = hb;
  const uint32_t cpu_was = bench_fast();
  const float area = 2 * HALO_PI * 100 * 20, cyc_ms = getCpuFrequencyMhz() * 1000.0f;  // CPU cycles in a ms
  struct V {
    const char *name;
    float frac;
    uint32_t track;
  } vs[] = {{"full", 1, 0}, {"arc 0.7", 0.7f, 0}, {"arc 0.7 + track", 0.7f, 0x303030}, {"arc 0.3 + track", 0.3f, 0x303030}};
  for (auto &v : vs) {
    uint32_t cyc = 0;
    for (int y = 0; y < HALO_H; y += HALO_ROWS) {
      hb = {tmp, y, min(HALO_ROWS, HALO_H - y), 0, HALO_W - 1, 0, HALO_W};
      const uint32_t c0 = esp_cpu_get_cycle_count();
      halo_ring(HALO_CX, HALO_CY, 100, 20, v.frac, 0xFF3060, v.track);
      cyc += esp_cpu_get_cycle_count() - c0;
    }
    LOG("bench ring %s: %.2f ms, %.0f cycles/px\n", v.name, cyc / cyc_ms, cyc / area);
  }
  struct R {
    const char *name;
    float x0, y0, x1, y1, r, a;
  } rs[] = {{"panel 368x448 r120", 0, -100, HALO_W, HALO_H - 100, 120, 1}, {"row 300x62 r31", 34, 200, 334, 262, 31, 1},
            {"row 300x62 r31 alpha 0.5", 34, 200, 334, 262, 31, 0.5f}};
  for (auto &v : rs) {
    uint32_t cyc = 0;
    for (int y = 0; y < HALO_H; y += HALO_ROWS) {
      hb = {tmp, y, min(HALO_ROWS, HALO_H - y), 0, HALO_W - 1, 0, HALO_W};
      const uint32_t c0 = esp_cpu_get_cycle_count();
      halo_rrect(v.x0, v.y0, v.x1, v.y1, v.r, 0x202024, v.a);
      cyc += esp_cpu_get_cycle_count() - c0;
    }
    const float area = (v.x1 - v.x0) * (fminf(v.y1, HALO_H) - fmaxf(v.y0, 0));
    LOG("bench rrect %s: %.2f ms, %.1f cycles/px\n", v.name, cyc / cyc_ms, cyc / area);
  }
  bench_back(cpu_was);
  hb = saved;
}

static volatile bool bench_req;
static void cmd_bench(const char *a) {  // the whole frame on one core, no output — what drawing costs
  if (!strcmp(a, "ring")) {  // in the frame task, between frames: nothing interrupts it there
    bench_ring_req = true;
    return;
  }
  static uint16_t *dummy;
  const bool was_paused = vt_paused;
  const uint32_t cpu_was = bench_fast();
  vt_paused = true;  // the state doesn't change while we measure
  delay(40);
  const uint32_t t0 = trace_now();
  for (int k = 0; k < 5; k++) render_full(dummy, false);
  LOG("bench: full frame on one core %.2f ms\n", (trace_now() - t0) / 5000.0f);
  vt_paused = was_paused;
  bench_back(cpu_was);
}

void halo_brightness(uint8_t level) {
  sketch_bright = level, bright_req = level;
}

void hf_lab_fill(int rgb565) {
  lab_fill = rgb565;
  halo_damage_all();
}
void hf_lab_bright(int level) {
  lab_bright = level;
}
void hf_lab_frames(bool on) {
  lab_frames_off = !on;
  if (frame_handle) xTaskNotifyGive(frame_handle);
}
bool hf_lab_job(void (*job)(), uint32_t timeout_ms) {
  lab_job_done = false, lab_job_fn = job;
  if (frame_handle && lab_frames_off) xTaskNotifyGive(frame_handle);
  for (const uint32_t t0 = millis(); !lab_job_done && millis() - t0 < timeout_ms;) delay(2);
  return lab_job_done;
}
int hf_lab_sketch_bright() {
  return sketch_bright;
}
bool hf_lab_frames_on() {
  return !lab_frames_off;
}
uint32_t hf_lab_ticks() {
  return lab_ticks;
}
uint32_t hf_lab_drawn() {
  return lab_drawn;
}

void halo_display_on(bool on) {
  disp_on = on, power_req = on;
}

void halo_display_idle(bool on) {
  idle_req = on;
}

bool halo_display_is_on() {
  return disp_on;
}

// The BOOT button — GPIO0 (pressed — 0): a press counts when it is down for two frames in a row after two frames up
// (contact bounce is shorter than a frame). The boot command is the same press from the port
static bool boot_swallow;  // BOOT woke the board (halo_power.cpp): this press has already "counted"

void hf_swallow_boot() {
  boot_swallow = true;
}

bool halo_boot_click() {
  static uint8_t hist = 0xFF;
  static bool down;
  hist = hist << 1 | (gpio_get_level(GPIO_NUM_0) ? 1 : 0);
  if (boot_cmd) return boot_cmd = false, true;
  if (boot_swallow) boot_swallow = false, down = true;
  if (!down && (hist & 3) == 0) return down = true;
  if (down && (hist & 3) == 3) down = false;
  return false;
}

bool halo_begin(HaloUpdate update, HaloDraw draw, const HaloConfig &c) {
  cfg = c;
  sketch_bright = c.brightness;
  m_update = update;
  m_draw = draw;
  hc_begin(cfg.name);
  if (hc_safe_mode()) return false;
  ht_bus_begin();  // the IO expander: panel power and reset — before the display; the board revision
  // SH8601 (V1) — at the clock of Waveshare's examples: 80 MHz has only been tested on the CO5300 (V2), where it is
  // above the datasheet's 50 MHz (Halo.h: HaloConfig.bus_hz)
  if (ht_rev() == HALO_REV_V1) cfg.bus_hz = min(cfg.bus_hz, (uint32_t)40000000);
  if (!hd_begin(cfg.bus_hz, cfg.buffers, cfg.brightness, ht_rev() == HALO_REV_V1 ? 0 : 16)) return hc_boot_done(), false;
  hc_stage(4);
  if (cfg.touch) ht_begin();
  pinMode(0, INPUT_PULLUP);  // BOOT button
  hc_stage(5);
  hc_boot_done();
  hu_begin();
  hl_begin();  // command power (halo_powerlab.cpp)
  half_go = xSemaphoreCreateBinary();
  half_done = xSemaphoreCreateBinary();
  halo_trace_name(TR_FRAME, "frame", 'X');
  halo_trace_name(TR_PREPARE, "prepare", 'X');
  halo_trace_name(TR_BAND, "band", 'X');
  halo_trace_name(TR_WAIT_HALF, "wait right half", 'X');
  halo_trace_name(TR_FINISH, "last band out", 'X');
  halo_trace_name(TR_REC, "rec", 'X');
  halo_trace_name(TR_STEP, "step", 'i');
  halo_trace_name(TR_CLOCK, "clock", 'i');  // before update: us until the screen shows the frame; 1 — behind the scan
  halo_command("shot", cmd_shot);
  halo_command("bench", cmd_bench);
  halo_command("rec", cmd_rec);
  halo_command("pause", [](const char *) { vt_steps = 0, vt_paused = true; });
  halo_command("resume", [](const char *) { vt_steps = 0, vt_paused = false; });
  halo_command("step", [](const char *a) { vt_steps += max(1, atoi(a)), vt_paused = true; });
  halo_command("clock", [](const char *a) { vt_fixed = !strcmp(a, "fixed"); });
  halo_command("slow", [](const char *a) { slowmo = 1 / constrain(atof(a), 1.0f, 100.0f); });
  halo_command("bright", [](const char *a) { halo_brightness(atoi(a)); });
  halo_command("boot", [](const char *) { boot_cmd = true; });
  halo_command("redraw", [](const char *) { halo_damage_all(); });
  halo_command("prof", [](const char *) { hp_on = !hp_on; });
  if (cfg.two_cores) xTaskCreatePinnedToCore(helper_task, "halo_helper", 4096, nullptr, 10, nullptr, 0);
  xTaskCreatePinnedToCore(frame_task, "halo_frames", 6144, nullptr, 5, &frame_handle, 1);
  LOG("halo: started, free internal %u KB, psram %u KB\n", heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024,
      heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024);
  return true;
}

void halo_loop() {
  hc_loop();
  if (report_ready) {
    const Stats &s = report;
    const float sec = cfg.report_ms / 1000.0f;
    if (s.drawn)
      LOG("%s: %.0f fps drawn of %.0f (%lu%% behind the scan), frame %.2f ms (max %.2f), %.1f bands %.0f%% of "
          "screen, update %.2f ms (max %.2f), missed %lu, late %lu\n", cfg.name, s.drawn / sec, s.ticks / sec,
          (unsigned long)(100 * s.chased / s.drawn), s.sum_us / 1000.0f / s.drawn, s.max_us / 1000.0f,
          (float)s.bands / s.drawn, 100.0f * s.px / s.drawn / (HALO_W * HALO_H),
          s.update_us / 1000.0f / max((uint32_t)1, s.ticks), s.update_max / 1000.0f, (unsigned long)s.missed,
          (unsigned long)s.late);
    else
      LOG("%s: idle (%.0f ticks/s), update %.2f ms\n", cfg.name, s.ticks / sec, s.update_us / 1000.0f / max((uint32_t)1, s.ticks));
    // ms per drawn frame: core 1 / core 0. (Known: the log cuts a line at 192 bytes, and this one is 190 with every
    // part under 10 ms and less than 27.8 h on the clock — past that it loses its last characters and its line break)
    if (hp_on && s.drawn) {
      static const char *const N[HP_PARTS] = {"text", "mask", "image", "rrect", "circle", "ring", "arc", "edge", "clear", "-"};
      char line[280];
      int n = snprintf(line, sizeof(line), "%s prof ms/frame (core1/core0):", cfg.name);
      for (int i = 0; i < HP_PARTS - 1; i++)
        n += snprintf(line + n, sizeof(line) - n, " %s %.2f/%.2f", N[i], hp_report[1][i] / 240000.0f / s.drawn,
                      hp_report[0][i] / 240000.0f / s.drawn);
      LOG("%s\n", line);
    }
    report_ready = false;
  }
  delay(5);
}
