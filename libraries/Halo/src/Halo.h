// Halo — our own UI library for the Waveshare ESP32-S3-Touch-AMOLED-1.8, written from scratch for this hardware.
// No LVGL, Arduino_GFX or sensor libraries: its own display driver (CO5300 or SH8601, QSPI + DMA), its own touch
// driver (CST820 or FT3168), the TCA9554 IO expander, its own frame engine and drawing. From Arduino — only
// setup()/loop() and Serial for commands.
// The screen is a 368 × 448 rectangle with rounded corners (HALO_CORNER); earlier Halo was for the round 1.75C.
//
// The main difference from AmoledMotion: only what has changed goes to the screen. The display has its own memory,
// and the bus is the bottleneck (the full 368×448 screen is ~8.2 ms of bus time out of 16.7 at 80 MHz,
// docs/instruments.md). The sketch reports where things changed (halo_damage), the engine redraws and sends only the
// bands of rows with changes, and if nothing changed the frame is not drawn at all.
//
// A frame (as in AmoledMotion, docs/smooth-motion.md, section 17):
//   TE signal → the 16-row bands with changes: each core draws its part straight into a DMA buffer → DMA queue
//   → update(dt) — the next frame's state (core 1), while waiting for the next TE.
//
// Example:
//   static float x = 100;
//   static void update(float dt) { x += 60 * dt; halo_damage_all(); }
//   static void draw() { halo_circle(x, HALO_CY, 30, 0x40C4FF); }
//   void setup() { halo_begin(update, draw); Serial.println("setup done"); }
//   void loop() { halo_loop(); }
#pragma once

#include <Arduino.h>
#include <esp_timer.h>

#pragma GCC push_options
#pragma GCC optimize("O3", "fast-math")

#define HALO_W 368
#define HALO_H 448
#define HALO_CX (HALO_W / 2.0f)  // the middle of the screen
#define HALO_CY (HALO_H / 2.0f)
// The corners of the panel's visible area are rounded: a screen shrunk in a transition is clipped to the same rectangle
#define HALO_CORNER 44.0f
#define HALO_ROWS 16                                // rows per band
#define HALO_BANDS ((HALO_H + HALO_ROWS - 1) / HALO_ROWS)
#define HALO_HOT IRAM_ATTR __attribute__((noinline))  // hot drawing code — in internal memory

// ---------- Startup ----------
struct HaloConfig {
  const char *name = "halo";  // "<name> start" in the log and the start of the fps line
  uint8_t brightness = 180;   // 0..255
  // Display bus: 80 MHz — the whole screen in ~8.2 ms. That is above what the CO5300's datasheet allows for pixels
  // over 4-wire QSPI (50 MHz; the SH8601's examples run at 40): it works on the one V2 board this was developed on,
  // as it did on the round 1.75C, and is not guaranteed. The ESP32-S3 makes 80 MHz / n, so the next step down is
  // 40000000 — twice the bus time, heavy frames then go behind the scan more often. V1 is capped at 40 MHz
  uint32_t bus_hz = 80000000;
  uint8_t buffers = 3;        // DMA buffers of 12 KB of internal memory each
  bool two_cores = true;      // wide bands are drawn by both cores
  bool touch = true;
  uint16_t report_ms = 5000;  // fps line to the log (0 — don't write it)
};
typedef void (*HaloUpdate)(float dt);  // core 1, once a frame: animations, finger → halo_damage
typedef void (*HaloDraw)();            // both cores, for each band with changes: draw everything that touches it
bool halo_begin(HaloUpdate update, HaloDraw draw, const HaloConfig &cfg = HaloConfig());
void halo_loop();  // in loop(): commands from the port, the log, instruments
void halo_brightness(uint8_t level);
// Screen: turn the panel off (commands 0x28 and Sleep In 0x10: the panel stops scanning, its boosters stop, the TE
// signal goes quiet — frames run on a timeout, 20 a second) — the board keeps running and update is called, but
// nothing is drawn or sent (the CPU drops to 80 MHz) and touches are not taken; on — Sleep Out, the registers again
// and 0x29, the whole screen redrawn: the picture is visible ~120 ms later. For a smooth brightness change —
// halo_brightness every frame
void halo_display_on(bool on);
bool halo_display_is_on();
// The panel's Idle Mode (0x39; off — 0x38): it refreshes at 15 Hz instead of 60 and shows only 8 colours — each channel
// fully on or off (a channel at half or more is on), so no anti-aliasing and no greys. For Always On in white text;
// applied between frames
void halo_display_idle(bool on);
// The CPU clock: by default the engine runs at full speed while it draws and drops to 80 MHz after half a second with
// nothing to draw (halo_frame.cpp). false — it leaves the clock alone (to set it yourself: setCpuFrequencyMhz)
void halo_cpu_scaling(bool on);
bool halo_boot_click();  // BOOT (GPIO0) pressed — in this frame, once per press (command boot — the same from the port)
// The PWR button — read by the AXP2101 power chip (polled every 100 ms): what happened since the last call — HALO_PWR_*
// bits. A short press — after release; a long one — after ~1.5 s, while it is still held (hold 6–10 s and the board
// powers off in hardware). The pwr and pwr long commands — the same from the port. Needs touch (cfg.touch): the chip
// is on its bus. Presses while the board sleeps (halo_sleep, really or "pretending") are not reported: PWR does not
// wake it, and the chip would hand them over only after the wake-up
enum : uint8_t { HALO_PWR_CLICK = 1, HALO_PWR_LONG = 2 };
uint8_t halo_pwr_event();
// Battery — from the same power chip, every 2 s (from any task; the battery command — to the log)
struct HaloBattery {
  bool ok;          // the power chip answered (ok = false — no data yet)
  bool present;     // battery connected
  bool usb;         // powered from USB
  bool charging;    // charging
  int8_t percent;   // 0..100 (the chip's "fuel gauge"), −1 — no battery
  uint16_t mv;      // battery voltage
};
HaloBattery halo_battery();
// The shared I2C bus (touch, IO expander, AXP2101, codec, PCF85063 clock, QMI8658 motion sensor — 0x6B), 400 kHz:
// a device on it (nullptr — did not answer) and its registers. The bus driver interleaves tasks itself — call from any
struct i2c_master_dev_t;
typedef i2c_master_dev_t *HaloI2c;
HaloI2c halo_i2c(uint8_t addr);
bool halo_i2c_write(HaloI2c d, uint8_t reg, uint8_t val);
bool halo_i2c_read(HaloI2c d, uint8_t reg, uint8_t *buf, int n);
// The PCF85063 real-time clock (0x51): time keeps running with the board off, as long as there is a battery or USB.
// Seconds of "wall" time (like UTC, no time zone). Read — false if there is no chip or the time is invalid (never set,
// power was lost, or the clock is stopped); can be called before halo_begin too. Write also starts a stopped clock
bool halo_rtc_read(time_t *t);
bool halo_rtc_write(time_t t);
// Sound: the speaker (ES8311 codec + amplifier). fill(buf, n) is called by the audio task (core 0): put n mono 16-bit
// samples, return how many it put (fewer than n — silence after that; silence longer than 150 ms — the amplifier is
// switched off). The rate — such that MCLK = 256·fs (16000 … 48000). Needs touch (cfg.touch): the codec is on its
// bus. Start when sound is needed: I2S takes ~6 KB of internal memory
typedef int (*HaloAudioFill)(int16_t *buf, int n);
bool halo_audio_begin(HaloAudioFill fill, int sample_rate = 22050);
// After 3 s of silence the sound switches itself off (codec, I2S, the codec's analog supply) and looks for sound 10
// times a second; kick — look now (call when playback starts: it then begins ~60 ms later instead of up to 160)
void halo_audio_kick();
void halo_audio_volume(int v);  // 0..100 (codec volume; 60 — as in AmoledAudio)
int halo_audio_get_volume();
// Touches: off (lock) — the finger is invisible to everyone; halo_finger_blocked() — touched while they are off (once
// per touch: show a hint)
void halo_touch_on(bool on);
bool halo_touch_is_on();
bool halo_finger_blocked();

// ---------- Sleep: ESP32 light sleep (docs/halo.md, section 12) ----------
// Memory and program stay — once awake, the board goes on from the same place, the picture is back in ~20–35 ms. To
// sleep — halo_sleep(ms) from update: the board falls asleep once the frame is on the screen. The screen stays as the
// sketch left it: turn it off beforehand (halo_display_on(false)) or leave a dim clock — the panel keeps the picture
// by itself. Woken by a touch (it presses nothing until the finger is lifted), BOOT (not counted as a press either),
// motion (if halo_motion_begin) and a timer (ms > 0). The next update sees halo_woke(). On USB power the board by
// default does not really sleep (after sleep the port goes quiet, a sleeping board can't be flashed), it only
// "pretends": the same wake-ups, the same halo_woke(), frames go on as usual. USB plugged in while it really sleeps
// is noticed within about a second (with the motion sensor on: between its polls), and it "pretends" from then on.
// The PWR button does not wake it: its signal does not reach the ESP32 (only the IO expander). Time during sleep is
// counted by the fast RC oscillator ÷ 256: 0.03–0.06 % off (the default, the slow one, ran 0.5 % fast) — a sketch
// with a real-time clock sets the time right from it after sleep (HaloWatch: clock_resync)
enum : uint8_t { HALO_WAKE_TOUCH = 1, HALO_WAKE_BOOT, HALO_WAKE_MOTION, HALO_WAKE_TIMER };
void halo_sleep(uint32_t ms = 0);  // from update; already asleep ("pretending") — only a new timer
uint8_t halo_woke();               // in update: the first frame after sleep — what woke it (HALO_WAKE_*), otherwise 0
bool halo_asleep();                // "pretending" to sleep (on USB): update runs, but the sketch should change nothing
void halo_sleep_on_usb(bool on);   // really sleep on USB too (for tests; off by default)
void halo_wake();                  // "pretending" (on USB): wake now, as from a touch (a serial command)
void halo_stay_awake(bool hold);   // don't really sleep while held (Wi-Fi, sound): a counter, true/false in pairs
// The QMI8658 motion sensor (I2C 0x6B): "wake on motion" — it watches the accelerometer by itself (128 samples a
// second) and sets a flag in its status register on a sample above the threshold. A board lying still stays quiet at
// 150 mg, picking it up triggers it. Its interrupt pin on this board goes only to the IO expander and cannot wake the
// chip: the flag is polled over I2C (awake — every 100 ms, in sleep — by a timer every 250 ms).
// It wakes only if the board lay still for 1.5 s before: put to sleep in the hand (BOOT) — it won't wake until it is
// put down and picked up again.
// Call in setup (waits for the sensor for up to 0.5 s); the sensor gives no other data in this mode. The motion
// command — the count, the last burst and the polls in sleep
bool halo_motion_begin(int mg = 150);
uint32_t halo_motion_count();      // how many times it fired since start (grows while the board is being moved)

// ---------- What changed ----------
// The area (inclusive) is redrawn in the next frame. Call from update (from commands is fine too).
// If a frame has no changes, it is not drawn and nothing goes to the bus.
void halo_damage(int x0, int y0, int x1, int y1);
void halo_damage_f(float x0, float y0, float x1, float y1);  // fractional edges — with a pixel of margin
void halo_damage_all();

// ---------- The band this task is drawing now ----------
struct HaloBand {
  uint16_t *buf;  // DMA buffer in the display's format
  int y, rows;    // the band's rows
  int x0, x1;     // the columns THIS task draws (touch only those)
  int bx, w;      // the buffer's first column and its width
};
extern __thread HaloBand hb;
static inline uint16_t *halo_row(int y) {
  return hb.buf + (y - hb.y) * hb.w - hb.bx;
}
static inline bool halo_hits(float x0, float y0, float x1, float y1) {  // does the shape touch this task's band part
  return y1 >= hb.y && y0 < hb.y + hb.rows && x1 >= hb.x0 && x0 <= hb.x1;
}

// ---------- Color: RGB565 in display order (high byte first) ----------
static inline uint16_t halo_565(uint32_t rgb) {
  const uint16_t c = ((rgb >> 8) & 0xF800) | ((rgb >> 5) & 0x07E0) | ((rgb >> 3) & 0x001F);
  return __builtin_bswap16(c);
}
// Color × brightness k (0..256) — "on black" this is exactly opacity
static inline uint32_t halo_dim(uint32_t rgb, int k) {
  return (((rgb >> 16 & 255) * k >> 8) << 16) | (((rgb >> 8 & 255) * k >> 8) << 8) | ((rgb & 255) * k >> 8);
}
// Blend a pixel with a color (r5, g6, b5 already in 565) at opacity a 0..256
static inline void halo_blend(uint16_t *p, int r5, int g6, int b5, int a) {
  const uint32_t v = __builtin_bswap16(*p);
  int R = v >> 11, G = (v >> 5) & 63, B = v & 31;
  R += ((r5 - R) * a + 128) >> 8;
  G += ((g6 - G) * a + 128) >> 8;
  B += ((b5 - B) * a + 128) >> 8;
  *p = __builtin_bswap16((R << 11) | (G << 5) | B);
}
// Fill x0..x1 of a row with one color — two pixels per write
static inline void halo_span(uint16_t *row, int x0, int x1, uint16_t c) {
  if (x0 > x1) return;
  uint16_t *p = row + x0, *e = row + x1 + 1;
  if ((uintptr_t)p & 2) *p++ = c;
  const uint32_t cc = c | ((uint32_t)c << 16);
  uint32_t *q = (uint32_t *)p;
  int n = (e - p) >> 1;  // two-pixel words; 8 words per loop pass
  for (; n >= 8; n -= 8, q += 8) q[0] = cc, q[1] = cc, q[2] = cc, q[3] = cc, q[4] = cc, q[5] = cc, q[6] = cc, q[7] = cc;
  for (; n > 0; n--) *q++ = cc;
  if ((uint16_t *)q < e) *(uint16_t *)q = c;
}

// ---------- Drawing (only inside draw) ----------
// Colors are 0xRRGGBB, alpha is 0..1. Shape edges are antialiased.
void halo_rect(int x0, int y0, int x1, int y1, uint32_t rgb);                                   // opaque
void halo_rrect(float x0, float y0, float x1, float y1, float r, uint32_t rgb, float alpha = 1);  // rounded
void halo_circle(float cx, float cy, float r, uint32_t rgb, float alpha = 1);
// A ring of radius r (at the middle of its thickness) and thickness w: an arc from 12 o'clock clockwise over the
// fraction frac (0..1) in color rgb, the rest is the track (0 — no track); the arc has round ends
void halo_ring(float cx, float cy, float r, float w, float frac, uint32_t rgb, uint32_t track = 0, float alpha = 1);
// An arc with round ends from angle a0 to a1 (radians from 12 o'clock clockwise, a0 < a1) along a circle of radius r,
// thickness 2·hw: the scroll indicator at the edge, the "worm" of the page dots
void halo_arc(float cx, float cy, float r, float hw, float a0, float a1, uint32_t rgb, float alpha = 1);
// Edge button (EdgeButton): a pill 2·hw wide from row top with rounded top corners rc, while the sides and the bottom
// follow an ellipse centered at (cx, cy): R vertically (the bottom follows the screen circle), R − pad horizontally
// (the sides are inset by pad); the joint of the pill and the ellipse is rounded with radius f
void halo_edge(float cx, float cy, float R, float top, float hw, float rc, float pad, float f, uint32_t rgb,
               float alpha = 1);
// Everything already drawn in the band outside the circle — to black (antialiased edge): a screen shrunk in a
// transition stays round
void halo_clip_circle(float cx, float cy, float r);
// The same outside a rectangle with rounded corners (center, half sides, corner radius): this is how a screen shrunk
// in a transition is clipped — to the shape of the panel itself
void halo_clip_rrect(float cx, float cy, float hw, float hh, float r);
// Dim by a factor k (0..1) everything already drawn inside the circle (antialiased edge): this is how a whole layer
// fades — a page while paging. Draw the layer at full brightness, then dim it: the background, icons and text darken
// with one multiply per pixel and one 4×4 dither threshold — together and alike, without hue jumps (rather than each
// with its own color and at its own moment)
void halo_fade_circle(float cx, float cy, float r, float k);

// ---------- Glyphs and icons (assets are made by tools/halo_assets.py) ----------
// Mask: 4 bits per pixel (0..15), a row is (w+1)/2 bytes, the left pixel is the high 4 bits. A font glyph and a
// one-color icon are the same thing (the icon is colored when drawn). ext — the first and last non-empty column of
// each row: empty parts are not iterated. Pixels are addressable — so a mask can be scaled smoothly. The columns in
// ext are bytes: a mask or an image wider than 256 px would lose what is right of column 255 (nothing checks it,
// tools/halo_assets.py included; the widest asset here is 87 px, and halo_text_arc clamps its own).
struct HaloMask {
  int16_t w, h;
  int16_t ox, oy, adv;  // for glyphs: offset from the pen (oy — from the top of the line), pen advance
  const uint8_t *bits;
  const uint8_t *ext;   // 2 bytes per row; first > last — the row is empty
};
struct HaloFont {
  int16_t size, line, ascent;  // point size, line height, from the top of the line to the baseline
  uint16_t count;
  const uint32_t *codes;       // glyph codes in ascending order
  const HaloMask *glyphs;
};
// A color icon (weather icon): the color is already multiplied by opacity ("as on black"), RGB565 in display order,
// plus a 4-bit opacity — to draw over any background
struct HaloImage {
  int16_t w, h;
  const uint16_t *px;
  const uint8_t *alpha;  // like a mask's bits
  const uint8_t *ext;
};
// Width of a text string (UTF-8), pixels
const HaloMask *halo_glyph(const HaloFont &f, uint32_t code);  // a font glyph (nullptr — no such glyph)
uint32_t halo_utf8_next(const char *&s);                       // the next character of a UTF-8 string
int halo_text_width(const HaloFont &f, const char *s, int spacing = 0);
// Text: (x, y) — top left of the line; align: 0 — from x, 1 — centered on x, 2 — up to x. scale ≠ 1 — scaled.
// bg ≥ 0 — a solid color bg (0xRRGGBB) under the text: glyph edges in precomputed colors, no blending (several times
// faster)
void halo_text(const HaloFont &f, const char *s, float x, float y, uint32_t rgb, float alpha = 1, int align = 0,
               float scale = 1, int spacing = 0, int32_t bg = -1);
void halo_mask(const HaloMask &m, float x, float y, uint32_t rgb, float alpha = 1, float scale = 1, int32_t bg = -1);
void halo_image(const HaloImage &im, float x, float y, float alpha = 1, float scale = 1);
// The vertical middle of a string's glyphs — from the top of the font line. To center text by its glyphs rather than
// by the font line: glyph middle at cy → line top = cy − mid·scale (this is how AmoledWear places text: text_center)
float halo_text_mid(const HaloFont &f, const char *s);
// Glyphs and masks at scale 1 — at a fractional pixel vertically, not on whole rows. Otherwise, while a list moves up
// and down, glyphs jitter by half a pixel against the pills (their edges are fractional). Reset before every update;
// whoever needs it sets it to true in update (not "= condition": other screens of the frame may set it too), it
// applies to the whole frame
extern bool halo_subpixel;
// A string along an arc at the screen edge (the time at the top, as on Wear OS) — into a mask. Made when the text
// changes (it is expensive: every glyph is rotated), drawn as an ordinary mask — halo_mask or an HI_MASK item. mid —
// the glyphs' middle (halo_text_mid), rad — the radius it lies on, angle — the angle of the string's middle (0 —
// 12 o'clock, clockwise), bottom — at the bottom of the screen (reads left to right, glyph tops face the center).
// *x, *y — where on screen the mask's top left corner goes. Frees the previous mask m (if this same function made it)
bool halo_text_arc(HaloMask &m, const HaloFont &f, const char *s, float mid, float rad, float angle, bool bottom = false,
                   int spacing = 0, float *x = nullptr, float *y = nullptr);

// ---------- Touch ----------
struct HaloTouchSample {
  int16_t x, y;
  uint32_t t_us;  // time of the touch interrupt
};
// The latest reports, newest first; 0 — no finger. Can be called from any task
int halo_touch_samples(HaloTouchSample *out, int max);

// ---------- Finger: touch, drag, tap, where the gesture started ----------
// halo_finger_update() — once a frame at the start of update. A synthetic finger for hands-free testing (port
// commands):
//   tap X Y | press X Y [ms] | swipe up|down|left|right [edge] | drag X0 Y0 X1 Y1 [ms]
//   fling X Y SPEED [DISTANCE] [up|down|left|right] — a fling: the finger moves steadily and lets go on the move (px/s)
// edge — a gesture from the screen edge (the shade from the top, the list from the bottom). The finger follows the
// animation clock: when paused — step by step.
enum : uint8_t { HALO_EDGE_NONE, HALO_EDGE_TOP, HALO_EDGE_BOTTOM, HALO_EDGE_LEFT, HALO_EDGE_RIGHT };
struct HaloFinger {
  bool down;            // finger on the screen
  bool pressed;         // touched down this frame
  bool released;        // lifted this frame
  bool tap;             // lifted quickly and barely moved
  bool dragging;        // moved past the threshold (10 px) — a gesture, not a press
  bool drag_start;      // became a gesture this frame: direction decided (claim it here — halo_finger_claim)
  bool horiz;           // the gesture is mostly horizontal (decided the moment the gesture starts)
  uint8_t edge;         // where it started: HALO_EDGE_…
  float x, y, x0, y0;   // now and where it touched down
  float vx, vy;         // velocity, px/s (over the last 60 ms)
  uint32_t t0;          // when it touched down (halo_ms)
  const void *owner;    // who claimed the gesture (halo_finger_claim) — the others leave it alone
};
extern HaloFinger halo_finger;
void halo_finger_update();
static inline bool halo_finger_claim(const void *who) {  // claim the gesture; true — it is yours
  if (!halo_finger.owner) halo_finger.owner = who;
  return halo_finger.owner == who;
}

// ---------- Springs (exact: the per-frame step is a 2×2 matrix, as in Compose for Wear OS) ----------
// response — in how many seconds it mostly reaches the target; damping < 1 — with overshoot, 1 — without.
// Change target and the motion goes on at the current velocity (an animation can be taken over midway).
struct HaloSpring {
  float x, v, target;
};
struct HaloSpringK {
  float m00, m01, m10, m11;
};
HaloSpringK halo_spring(float response, float damping);
void halo_spring_run(HaloSpring &s, const HaloSpringK &k, float dt);  // near the target — snaps exactly onto it
static inline void halo_spring_set(HaloSpring &s, float v) {
  s.x = s.target = v, s.v = 0;
}
// Material 3 springs (androidx MotionScheme): position and size — no overshoot, expressive — a slight overshoot
#define HALO_M3_DEFAULT 0.281f, 1.0f
#define HALO_M3_FAST 0.168f, 1.0f
#define HALO_M3_SLOW 0.390f, 1.0f
#define HALO_M3X_DEFAULT 0.336f, 0.75f
#define HALO_M3X_FAST 0.222f, 0.70f
#define HALO_M3X_SLOW 0.444f, 0.80f
#define HALO_M3_PAGER 0.1405f, 1.0f  // page snapping (Horologist, stiffness 2000)
// Compose stiffness → response
static inline float halo_stiff(float k) {
  return 2 * 3.14159265f / sqrtf(k);
}

// ---------- Curves (cubic-bezier, as in CSS and Compose) ----------
// A 65-point table is computed once; per frame — two neighboring points and interpolation between them
struct HaloEase {
  float v[65];
};
void halo_ease_make(HaloEase &e, float x1, float y1, float x2, float y2);
static inline float halo_ease(const HaloEase &e, float t) {
  t = (t < 0 ? 0 : t > 1 ? 1 : t) * 64;
  const int i = (int)t;
  return i >= 64 ? e.v[64] : e.v[i] + (e.v[i + 1] - e.v[i]) * (t - i);
}
// "Rubber band" past the edge: finger travel past the edge d → visible offset (the farther, the tighter, as in iOS)
float halo_rubber(float d, float k = 0.55f);

// ---------- Items: they notice their own changes and ask to redraw the old and the new place ----------
// In update set the fields and call halo_item_commit; in draw — halo_item_draw. alpha = 0 — the item is hidden.
enum : uint8_t { HI_TEXT, HI_MASK, HI_IMAGE, HI_RRECT, HI_CIRCLE, HI_RING, HI_ARC, HI_EDGE };
struct HaloItem {
  uint8_t kind = HI_TEXT;
  float x = 0, y = 0;            // center; text: x by align (0 — left edge, 1 — center, 2 — right), y — line middle
  float scale = 1, alpha = 1;
  uint32_t color = 0xFFF8EE;
  uint32_t color2 = 0;           // ring: the track
  const HaloFont *font = nullptr;
  const char *text = nullptr;    // the sketch's string: if its contents change, the item notices
  int8_t align = 1, spacing = 0;
  const HaloMask *mask = nullptr;
  const HaloImage *image = nullptr;
  float w = 0, h = 0, r = 0, v = 0;  // pill: w×h, corners r; circle: r; ring: r, w — thickness, v — arc fraction
  float a0 = 0, a1 = 0;              // arc (HI_ARC): r, w — thickness, from angle a0 to a1 (radians from 12 o'clock)
  // Edge button (HI_EDGE, Wear OS EdgeButton): (x, y) — the center of the screen circle, r — the radius the button's
  // bottom follows; h — the button's height from the bottom of that circle, w — the width at the top, v — the top
  // corners' rounding; the sides follow the screen's curve inset by 20 px (an ellipse), the bottom is a smooth arc,
  // the joint of the top and the sides is rounded by 24 px. Scale — from the circle's center
  // The item lies on black (or on an item that itself fades the same way on black): opacity is drawn as a dimmer
  // color, not by blending — on black it is the same thing, but 5 times cheaper (42 cycles per pixel → 7)
  bool on_black = false;
  // The text or mask lies entirely on this item — a solid pill or a circle with on_black (or on the black screen:
  // &halo_black): glyph edges in 16 precomputed colors over its color, no blending per pixel (text is several
  // times cheaper)
  const HaloItem *on = nullptr;
  // internal
  float b[4] = {0, 0, -1, -1};
  uint32_t hash = 0;
  bool shown = false;
};
void halo_item_commit(HaloItem &it);
void halo_item_draw(const HaloItem &it);
extern const HaloItem halo_black;  // "the black screen" for HaloItem.on

// ---------- Pages sideways with dots at the bottom (as in the WearKit gallery) ----------
struct HaloPager {
  int count = 1, page = 0;
  HaloSpring off = {0, 0, 0};  // offset in pages: 0 — the first
  bool drag = false;
  HaloItem dots[8];
};
void halo_pager_begin(HaloPager &p, int count);
void halo_pager_update(HaloPager &p, float dt, bool enabled = true);  // finger (horizontal gesture) + spring
static inline float halo_pager_x(const HaloPager &p, int i) {  // x offset of page i
  return (i - p.off.x) * HALO_W;
}
static inline bool halo_pager_visible(const HaloPager &p, int i) {
  return fabsf(i - p.off.x) < 0.999f;
}
void halo_pager_go(HaloPager &p, int page);
void halo_pager_draw(const HaloPager &p);  // the dots

// ---------- Wear OS card list (TransformingLazyColumn) — as in AmoledWear (projects/WearKit) ----------
// The finger scrolls the list one to one, let go — inertia; past the ends — "rubber band" and a spring back. The
// layout goes from the "anchor" (the item near the middle of the screen): it follows the finger exactly, the others
// line up against it already shrunk — near the top and bottom edges of the screen the cards shrink to 0.6 and fade.
// Example — projects/HaloWatch.
//   halo_list_init(menu, heights, n, 64, 300, true);   // at startup: heights, top at rest, bottom of the last
//   in update: halo_list_update(menu, dt);  for (i…) if (halo_list_item_visible(menu, i)) — menu.fx[i]: where and how
#define HALO_LIST_MAX 24
struct HaloListFx {
  float top, s, a_bg, a_c;  // top on screen, scale, opacity of the background and of the content
};
struct HaloList {
  int n;
  float h[HALO_LIST_MAX], cum[HALO_LIST_MAX], total;
  float top, bottom;  // top of the first item at rest; the bottom of the last — no higher than bottom
  float gap, edge;    // gap (8 px) and scale at the edge (0.6)
  bool header;        // item 0 is a header: it doesn't shrink, it fades only at the bottom edge
  float scroll;       // top of the first item (before layout)
  float fling_v;      // px/s
  bool flinging, back_on, moving;
  HaloSpring back;    // to the edge: roll up to it, bounce off it or come back from past it
  HaloSpringK back_k; // its stiffness — its own each time (depends on the speed)
  float g_start, g_ref, last;
  HaloListFx fx[HALO_LIST_MAX];
};
void halo_list_init(HaloList &l, const float *heights, int n, float top, float bottom, bool header = false);
void halo_list_reset(HaloList &l);  // to the start and at rest (no inertia or snapping), layout — at once
// In update after halo_finger_update. take_touch — whether the list may claim a vertical gesture
void halo_list_update(HaloList &l, float dt, bool take_touch = true);
static inline float halo_list_min(const HaloList &l) {
  return l.bottom - l.total;
}
float halo_list_progress(const HaloList &l);  // where the list is: 0 — at the start, 1 — at the end (scroll indicator)
float halo_list_visible(const HaloList &l);   // what fraction of the list is visible
static inline bool halo_list_item_visible(const HaloList &l, int i) {
  return l.h[i] > 0.5f && l.fx[i].a_bg > 0.004f && l.fx[i].top < HALO_H && l.fx[i].top + l.h[i] * l.fx[i].s > 0;
}
int halo_list_hit(const HaloList &l, float y);  // which item is under screen point y (−1 — none)

// ---------- Text whose characters change by rolling (clock digits, date, temperature) ----------
// When a character changes, the old one slides up and fades out, the new one rises from below and fades in (a spring
// with a slight overshoot); several changed ones go in a cascade right to left (as in a mechanical counter).
// Characters differ in width: the neighbors move to their new places on a spring, and so does the string width (for a
// pill under the text). Each character is its own item: only the changing ones go to the bus. Example — the
// projects/HaloWatch watch face (face.h).
//   halo_roll_init(clock, f_time, "0123456789");   at startup (the glyph middle — from this string)
//   halo_roll_set(clock, "09:42");                 changed — animation (animate = false — at once)
//   in update: halo_roll_update(clock, dt);  halo_roll_layout(clock, HALO_CX, HALO_CY, 0xFFFFFF, 1, &halo_black, v);
//   in draw: halo_roll_draw(clock);
#define HALO_ROLL_MAX 16
struct HaloView;
struct HaloRollCell {
  uint32_t code, old;  // the character now and the one leaving (0 — none)
  HaloSpring x;        // the character's left edge from the anchor point, px
  HaloSpring t;        // the change: 0 → 1
  float wait;          // how long to wait until the change starts (cascade), s
  HaloItem in, out;
};
struct HaloRoll {
  const HaloFont *font = nullptr;
  int8_t align = 1, spacing = 0;  // 0 — from x, 1 — centered, 2 — up to x
  float mid = 0;                  // the glyph middle from the top of the line (halo_text_mid)
  float rise = 0;                 // how many px the characters travel (0 — 0.4 of the digit height)
  float stagger = 0.07f;          // delay between cascade characters, s (the whole cascade — no longer than 0.3 s)
  // Tabular digits (set before halo_roll_init): every digit gets a cell of the same width (the font's widest digit),
  // the glyph centered in its cell (and non-digits centered in their own). "11:11" and "08:58" are then the same
  // width, nothing shifts when digits change, and in a centered "HH:MM" the colon stands exactly at the anchor point
  bool tabular = false;
  float cell = 0;                 // digit cell width (computed by halo_roll_init)
  int n = 0;
  HaloSpring w;                   // string width (moves along with the characters)
  HaloRollCell c[HALO_ROLL_MAX];
};
void halo_roll_init(HaloRoll &r, const HaloFont &f, const char *mid_ref, int align = 1, int spacing = 0);
void halo_roll_set(HaloRoll &r, const char *s, bool animate = true);
void halo_roll_update(HaloRoll &r, float dt);
// (x, y): x — by align, y — the glyph middle. on — what the text lies on: &halo_black or a solid pill with on_black
// (then a character fades to the pill's color rather than to black). Through the screen view v — like halo_view_commit
void halo_roll_layout(HaloRoll &r, float x, float y, uint32_t color, float alpha, const HaloItem *on, const HaloView &v);
void halo_roll_draw(const HaloRoll &r);
static inline float halo_roll_width(const HaloRoll &r) {  // string width now (mid-animation — an in-between one)
  return r.w.x;
}
bool halo_roll_busy(const HaloRoll &r);  // a change or a move is in progress
// What the string will draw once the change is over: the "ink" from x0 to x1 relative to the anchor point (x in
// halo_roll_layout); false — empty. To place neighbors by the real width of the digits rather than by their place in
// the mockup. from, to — only the characters with these indices (e.g. the digits without the degree sign)
bool halo_roll_ink(const HaloRoll &r, float &x0, float &x1, int from = 0, int to = HALO_ROLL_MAX);

// ---------- Navigation (Wear OS 6): the main screen and a screen opened over it ----------
// Open — the Android 16 transition (the new one slides in from the right and grows from 0.8, the main one shrinks to
// 0.85, moves left and dims to 0.6); back — a swipe from the left edge, following the finger (and the back command).
// The numbers are as in AmoledWear (wear_nav.cpp, docs/wear-motion.md). There are no screen snapshots: both screens
// are drawn live — each places its items through a "view" (offset, scale from the middle, brightness), and the
// transition starts in the same frame.
//   static void menu_layout(const HaloView &v) { title.x = HALO_CX, title.y = 100; …; halo_view_commit(title, v); }
//   halo_nav_begin({nullptr, menu_update, menu_layout, menu_draw});
//   in update: halo_nav_update(dt);  in draw: halo_nav_draw();
//   in menu_update: if (an entry was pressed) halo_nav_open({detail_enter, detail_update, detail_layout, detail_draw});
struct HaloView {
  float x = 0, y = 0, s = 1, a = 1;  // offset, scale from the middle of the screen, brightness (0 — screen not visible)
  bool over = false;                 // a screen over another: at a < 1 — by blending (it is not black underneath)
};
static inline float halo_view_x(const HaloView &v, float x) {
  return HALO_W / 2.0f + v.x + (x - HALO_W / 2.0f) * v.s;
}
static inline float halo_view_y(const HaloView &v, float y) {
  return HALO_H / 2.0f + v.y + (y - HALO_H / 2.0f) * v.s;
}
// An item placed as on the screen at rest — through the screen view, then halo_item_commit. The view changes the
// item's own fields: set x, y, scale, alpha (and on_black, on) again EVERY frame, even if they are constant
// (scale = 1), or the transitions' scale will accumulate
void halo_view_commit(HaloItem &it, const HaloView &v);
struct HaloScreen {
  void (*enter)();                    // opened (this frame's finger is not for it)
  void (*update)(float dt);           // finger and springs — only while the screen is in place (frozen in a transition)
  void (*layout)(const HaloView &v);  // every frame: place its items through the view (a = 0 — hide)
  void (*draw)();                     // halo_item_draw of its items
  // The screen covers its whole area with an opaque background itself (as the pages in HaloWatch do): the black panel
  // under it while it fades in is not needed — the screen's translucent background dims the main one beneath anyway
  bool opaque;
  // The gesture from this screen (the main one or one opened on it) to the watch face (halo_nav_face) — to match how
  // the screen moves: HALO_HOME_*; 0 — a swipe down from the top edge
  uint8_t home;
};
enum : uint8_t {
  HALO_HOME_DOWN = 1,  // swipe down from the top edge: everything moves down (lists — like the gallery's list)
  HALO_HOME_UP = 2,    // swipe up from the bottom edge: all moves up, the page dots stretch (pagers — like weather)
  HALO_HOME_BOTH = 3,  // both; on a list — only from the very edge (top 90 px, bottom 70), the rest scrolls
};
void halo_nav_begin(const HaloScreen &home);
// The watch face is under everything: startup is on it; transitions between it and the main screen — Fade following
// the finger. A swipe up on the face — to the main screen; from the main one and a screen opened on it — its gesture
// (HaloScreen::home: down from the top edge, started above zone px, or up from the bottom one, started below H − 70,
// or both). On arriving at the face the opened screen is closed, and the main one's enter is called: next time it
// opens from the start (going back with the left gesture, by contrast, the main one stays where it was). The face
// command — to the face, face off — to the main screen
void halo_nav_face(const HaloScreen &face, float zone = 90);
bool halo_nav_on_face();  // the face is visible (and not moving)
void halo_nav_to_face(bool face);  // to the face / the main screen (commands face, face off; from main or one on it)
// A screen right over the watch face (one of its items was pressed — the weather pill): transition fx from the item
// centered at (x, y) of size w×h. Back — a swipe up from the bottom edge (started below H − 70): the transition follows
// the finger; let go a third of the way or flung up — close, otherwise back (and the back command). The gallery does
// not slide in meanwhile
enum : uint8_t {
  HALO_FX_ZOOM,   // the screen grows out of the item, the face "zooms into" it and fades (like an app from its icon)
  HALO_FX_FADE,   // Material fade through: face fades out, then the screen fades in, growing from 0.92 — the cheapest
  HALO_FX_SLIDE,  // all moves up: the screen from below, the face up; back — the screen goes up, the face from below
  HALO_FX_COUNT
};
extern const char *const HALO_FX_NAME[HALO_FX_COUNT];
void halo_nav_face_open(const HaloScreen &screen, uint8_t fx, float x, float y, float w, float h);
float halo_nav_pull();  // the back (and to-face) gesture from below: px pulled (then springs to 0); 0 — not pulled
// From the main screen or one opened on it (a stack of up to 4 levels); if the main one was still settling into place —
// straight into place. Back (the left gesture, halo_nav_back) — one level down
void halo_nav_open(const HaloScreen &screen);
void halo_nav_back();
void halo_nav_back_zone(float x);  // back swipe — if started left of x (default 60 px = 30 dp, as in Android 16)
void halo_nav_update(float dt);    // in update after halo_finger_update
void halo_nav_draw();              // in draw
bool halo_nav_at_home();  // the main one is in place (with a face — also while settling, released): a screen can open

// ---------- Animation time (virtual when paused and stepping) ----------
// Runs with the frames: in update it is the moment the screen will show the frame being prepared (the start of its
// scan), and dt is the step between such moments (a multiple of 1/60 s). Everything that times gestures and animations
// takes it from here: then pause/step show any moment exactly. Commands: pause, step N, resume, clock fixed|real
uint32_t halo_us();
uint32_t halo_ms();

// ---------- Commands, log ----------
void halo_command(const char *name, void (*fn)(const char *args));
extern volatile bool halo_quiet;  // data is being streamed to the port — the log stays quiet
void halo_logf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#define LOG(...) halo_logf(__VA_ARGS__)
void halo_serial_binary(bool on);  // own data output: the log stays quiet, the port waits for a reader

// ---------- Instruments: trace (format as in AmoledBoard, read by tools/trace.py) ----------
enum : uint8_t {
  TR_TE = 1, TR_SCAN, TR_DMA, TR_WIN, TR_BLIT_WAIT, TR_TOUCH, TR_TOUCH_READ, TR_LVGL, TR_LVGL_FLUSH, TR_CMD,
  TR_HEAP = 12, TR_HEAP_BLOCK, TR_PSRAM, TR_LOAD0, TR_LOAD1, TR_TEMP,
  TR_FRAME = 20, TR_PREPARE, TR_BAND, TR_WAIT_HALF, TR_FINISH, TR_REC, TR_STEP, TR_CLOCK, TR_FINGER,
  TR_USER = 40, TR_LAST = 63,
};
extern volatile bool halo_trace_on;
void halo_trace_put(uint8_t ev, uint32_t t, uint16_t a, uint16_t b);
// Always inlined: GPIO interrupts call them too (from IRAM). A separate copy, which the compiler puts in flash,
// crashed the board when an interrupt came during a flash write from the other core (Wi-Fi, settings): "Cache
// disabled but cached memory region accessed" — with the trace on
#define HALO_INLINE static inline __attribute__((always_inline))
HALO_INLINE uint32_t trace_now() {
  return (uint32_t)esp_timer_get_time();
}
HALO_INLINE void trace_mark(uint8_t ev, uint16_t a = 0, uint16_t b = 0) {
  if (halo_trace_on) halo_trace_put(ev, trace_now(), a, b);
}
HALO_INLINE void trace_span(uint8_t ev, uint32_t t0, uint16_t b = 0, uint32_t t1 = 0) {
  if (!halo_trace_on) return;
  const uint32_t d = (t1 ? t1 : trace_now()) - t0;
  halo_trace_put(ev, t0, d > 65535 ? 65535 : d, b);
}
HALO_INLINE void trace_count(uint8_t ev, uint16_t v) {
  if (halo_trace_on) halo_trace_put(ev, trace_now(), v, 0);
}
void halo_trace_name(uint8_t ev, const char *name, char kind);
void halo_trace_pump();

// ---------- Fast replacements for what is slow on the ESP32-S3 ----------
#define HALO_PI 3.14159265f
static inline float halo_sqrt(float x) {  // 1/√x by the bit trick + 2 Newton steps: ~20 cycles instead of ~300
  if (x <= 0) return 0;
  union {
    float f;
    uint32_t i;
  } u = {x};
  u.i = 0x5f3759df - (u.i >> 1);
  float y = u.f;
  y = y * (1.5f - 0.5f * x * y * y);
  y = y * (1.5f - 0.5f * x * y * y);
  return x * y;
}
static inline int halo_floor(float x) {
  const int i = (int)x;
  return i - (x < i);
}
static inline float halo_clamp01(float v) {
  return v < 0 ? 0 : v > 1 ? 1 : v;
}

#pragma GCC pop_options
