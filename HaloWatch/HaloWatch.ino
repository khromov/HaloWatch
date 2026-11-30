// HaloWatch — the watch face and the WearKit carousel, on our own Halo library.
//
// The home screen is the watch face from the mockup (face.h): date, time, a weather pill; everything that changes is
// animated (digits and letters roll, the weather icon swaps). A tap changes everything at once (a demo), a tap on the
// pill opens the weather right over the face (the Fade transition; the command fx N tries Zoom or Slide until a reboot;
// back — swipe up from the bottom edge: halo_nav_face_open). Swipe up on the face — a Fade transition to the gallery, swipe down from its top
// edge — back to the face (halo_nav_face); every gallery screen has its own gesture back to the face (Pages and
// Weather — up from the bottom edge, Settings and the stubs — both). Back on the face — next time the gallery starts
// from the beginning.
//
// The gallery is the WearKit carousel: a Wear OS list of cards (TransformingLazyColumn: near the top and bottom edges
// of the screen the cards shrink and fade, inertia, "rubber" past the ends), the time at the top (scrolls away), a
// scroll indicator at the right edge (fades out after 2 s), a tap on a card — the Android 16 transition, back — a
// swipe from the left edge that follows the finger. The numbers are the same as in projects/WearKit. The AMOLED-1.8's
// screen is a 368 × 448 rectangle (before it HaloWatch was for the round 1.75C): everything that followed the
// screen's circle (the time along an arc, the indicator and the page dots along arcs, the edge button along the curve)
// is straight here, along the edges.
//
// The on-screen UI is in English, in Google Sans Flex with rounded stroke ends (as on Wear OS 6). Five cards:
// "Pages" — the WearKit "Pages" example (dots and paging), "Weather" — the weather from the mockup (weather.h),
// "Settings" — the settings sections (settings.h; "Display" — brightness with the WearKit slider, display.h;
// "Battery" — battery.h), "Music" — the player (player.h), "Alarm" — a stub: a screen with the name in the middle.
// Left alone for 15 s the screen dims to Always On and the board sleeps (power.h); BOOT fades the screen out fully and
// puts the board to sleep; PWR is the lock: a press — touches do nothing, brightness at its lowest; a long press — back
// to how it was (display.h).
//
// What comes from where (lib/Halo, docs/halo.md): the list — halo_list_* (a port of the AmoledWear list), transitions
// — halo_nav_* (as in AmoledWear, but both screens live, no snapshots). This version doesn't touch Wi-Fi: the time
// comes from the board's real-time clock (PCF85063), and if it isn't set yet — a random date and time (start_clock
// below); set it with the time command (tools/halo_time.py sends the computer's time). Only what changed goes to the
// screen: at rest no frames are drawn at all.
// Commands: face / face off (face / gallery), open N (0 — "Pages" … 4, 5 — the edge button), back, page N, demo, wx N,
// fx N, tick [N], day, tap/press/swipe/drag/fling (a synthetic finger); instruments — trace, rec, shot, prof, sys, log.
#pragma GCC optimize("O3", "fast-math")
#include <Halo.h>
#include "src/halo_assets.h"

#define W HALO_W
#define H HALO_H
#define CX HALO_CX
#define CY HALO_CY
#define DP 2.0f  // 1 Wear OS dp ≈ 2 pixels of this screen
// The mockups (face, weather, player) were measured on the round 466 px screen — this is their middle; on this screen
// the middle is CX, CY
#define MOCK_C 233.0f
static inline float ry(float y) {  // a height from the round screen's layout → this one (middle to middle)
  return CY + (y - MOCK_C);
}
// The time: from the board's real-time clock (PCF85063: it keeps going while the board is off, as long as there is a
// battery or USB). Not set yet (or it lost power) — a random date and time in 2026, kept until a reboot; the command
// time YYYY-MM-DD HH:MM[:SS] (tools/halo_time.py sends the computer's) sets both. Wall time without a time zone: the
// system clock runs in UTC. Until it is known (the first moments of setup) — not valid: "--:--". "Real" — it is not
// the random one: only then is anything recorded against it (the battery history); clock_rtc — the RTC holds it too
static volatile bool clock_ok, clock_real, clock_rtc;
static inline bool halo_clock_valid() {
  return clock_ok;
}
static inline bool halo_clock_real() {
  return clock_real;
}
static void set_clock(time_t t) {
  const struct timeval tv = {t, 0};
  settimeofday(&tv, nullptr);
  clock_ok = true;
}
static void start_clock() {
  setenv("TZ", "UTC0", 1), tzset();
  time_t t;
  if (halo_rtc_read(&t) && t > 1735689600) {  // after 2025
    clock_real = clock_rtc = true;
    return set_clock(t), LOG("clock: from the RTC\n");
  }
  set_clock((time_t)(1767225600 + esp_random() % (365 * 86400)));  // 2026-01-01 + up to a year
  LOG("clock: the RTC is not set — a random time (command time YYYY-MM-DD HH:MM sets it)\n");
}
// After every sleep (power.h): the system clock against the RTC. Asleep it is counted by an RC oscillator — 0.03–0.06 %
// off, up to a minute a day — and was read from the RTC only at start. A step only from 2 s: the RTC gives whole
// seconds, and its second does not turn when ours does
static void clock_resync() {
  time_t r;
  if (!clock_rtc || !halo_rtc_read(&r)) return;
  const long off = (long)(r - time(nullptr));
  if (labs(off) < 2) return;
  set_clock(r);
  LOG("clock: %+ld s, from the RTC\n", off);
}
static void cmd_time(const char *a) {
  int Y, M, D, h, m, sec = 0;
  // The RTC's years are 2000..2099
  if (sscanf(a, "%d-%d-%d %d:%d:%d", &Y, &M, &D, &h, &m, &sec) >= 5 && Y >= 2025 && Y <= 2099 && M >= 1 && M <= 12 &&
      D >= 1 && D <= 31 && h >= 0 && h < 24 && m >= 0 && m < 60 && sec >= 0 && sec < 60) {
    struct tm t = {};
    t.tm_year = Y - 1900, t.tm_mon = M - 1, t.tm_mday = D, t.tm_hour = h, t.tm_min = m, t.tm_sec = sec;
    const time_t v = mktime(&t);  // TZ is UTC
    // The RTC first: the frame task's resync (clock_resync, after a wake-up) reads it, and with the system clock set
    // first it could put the old time back in between
    clock_rtc = halo_rtc_write(v), clock_real = true;
    set_clock(v);
    LOG("clock: set, RTC %s\n", clock_rtc ? "written" : "NOT written");
  } else if (*a) {
    LOG("time YYYY-MM-DD HH:MM[:SS]\n");
  }
  const time_t now = time(nullptr);
  char s[32];
  strftime(s, sizeof(s), "%Y-%m-%d %H:%M:%S", gmtime(&now));
  time_t r;
  LOG("time: %s (RTC %s)\n", s, halo_rtc_read(&r) ? (labs((long)(r - now)) <= 2 ? "same" : "differs") : "not set");
}
// Colors — as in AmoledWear
#define TEXT 0xFFF8EE     // warm white
#define DIM 0x9E9E9E      // secondary
#define CARD_HI 0x2E3034  // button (surfaceContainerHigh)

static HaloSpringK K_M3_DEFAULT, K_PRESS, K_RELEASE, K_SC_VIS, K_PAGER;
struct Press {  // a button press (press_update below)
  HaloSpring s;
  bool going_down;
};

// Text by the middle of its letters (mid — halo_text_mid) at (x, y): that's how WearKit places text (text_center).
// on — what it lies on (a solid card, a circle or &halo_black): the letters' edges then come in ready colors, with no
// blending
static void text_mid(HaloItem &it, const HaloFont &f, const char *s, float mid, float x, float y, float sc,
                     uint32_t color, float alpha, const HaloItem *on) {
  it.kind = HI_TEXT, it.font = &f, it.text = s, it.align = 1, it.color = color, it.on_black = false, it.on = on;
  it.x = x, it.y = y + (f.line / 2.0f - mid) * sc, it.scale = sc, it.alpha = alpha;
}
// Text from the left edge x, the baseline at y
static void text_base(HaloItem &it, const HaloFont &f, const char *s, float x, float y, float sc, uint32_t color,
                      float alpha, const HaloItem *on) {
  it.kind = HI_TEXT, it.font = &f, it.text = s, it.align = 0, it.color = color, it.on_black = false, it.on = on;
  it.x = x, it.y = y + (f.line / 2.0f - f.ascent) * sc, it.scale = sc, it.alpha = alpha;
}

// ---------- Press (as on Wear OS buttons: RoundButton.kt) ----------
// 0 — released, 1 — pressed. The press is a very fast spring (fast × 9), the release a slow one with a bounce. Even a
// short tap plays the press out to at least 0.75 and only then releases: the press is always visible
static void press_update(Press &p, bool held, float dt, const HaloSpringK &k_down = K_PRESS) {
  if (held) p.going_down = true;
  else if (p.going_down && p.s.x >= 0.75f) p.going_down = false;
  p.s.target = p.going_down ? 1 : 0;
  halo_spring_run(p.s, p.going_down ? k_down : K_RELEASE, dt);
}

// ---------- Cards ----------
struct Entry {
  const char *title, *sub, *icon;  // the icon — Font Awesome (font ic24)
  uint32_t color;
};
static const Entry ENTRIES[] = {
    {"Pages", "dots and paging", "", 0x78D9EC},
    {"Alarm", "rings at 7:30", "", 0xFDD663},
    {"Music", "piano classics", "", 0xF6B5EA},
    {"Weather", "now and hourly", "", 0xFFB030},
    {"Settings", "display brightness", "", 0xA8C7FA},
};
#define N_ENTRIES (int)(sizeof(ENTRIES) / sizeof(ENTRIES[0]))

// ---------- Menu: the list of cards ----------
#define M_ITEM_H 104.0f  // a button with a subtitle: 52 dp
#define M_ITEM_W 328.0f  // 20 px to each screen edge
#define M_HEAD_H 64.0f
#define TT_Y 24.0f       // the middle of the top time's letters
// The edge button at the end of the list (EdgeButton, as in the WearKit "Edge button" example): on the rectangular
// screen it is a capsule at the bottom edge, narrower than the cards. It grows from below as the list is scrolled to
// the end: the height follows the scroll exactly, and a jump of more than 16 dp without scrolling goes by a 400/1
// spring (ScreenScaffold.kt). Below 30 dp the background fades out, below 38 dp the label (EdgeButton.kt). A press
// "squeezes" the corners, as on the cards; it opens the "More" stub
#define EB_FULL 92.0f          // full height
#define EB_BOT (H - 12.0f)     // the button's bottom — 6 dp from the edge
#define EB_W 260.0f
#define EB_ID N_ENTRIES        // open N_ENTRIES — the button's screen
// Scroll indicator (ScrollIndicator): at the right edge, a 50 dp track centered vertically, 4 dp thick
#define SC_X (W - 10.0f)
#define SC_LEN (50 * DP)
#define SC_W 8.0f
static HaloList menu;
static Press m_press[N_ENTRIES];
static int m_armed = -1, open_req = -1, cur;  // cur — the open item
static volatile int cmd_open = -1;
static float tt_k = 1;             // the top time: 1 — in place, 0 — scrolled away (ScrollAway)
static float ui_lock;              // lock (display.h): 0..1 — the top time fades over the first half, then the padlock
static int pw_bright = -1;         // Always On (power.h): the panel brightness in it (−1 — display.h's own)
static bool pw_keep_lit;           // fading to Always On or in it: at zero brightness don't turn the panel off
static HaloSpring sc_pos;          // scroll indicator: position (catches up in 500 ms)
static HaloSpring sc_vis;          // and visibility: shown while scrolling, fades after 2 s of rest (spring k=400)
static uint32_t sc_idle_ms;
static float mid_head, mid_icon, mid_time;
static char time_str[8] = "--:--";
static int clock_h = -1, clock_m = -1;
static HaloItem m_head, m_time, m_sc[3];
static HaloItem m_bg[N_ENTRIES], m_disc[N_ENTRIES], m_icon[N_ENTRIES], m_title[N_ENTRIES], m_sub[N_ENTRIES];
static HaloSpring eb_h;  // the edge button's visible height, px
static HaloSpringK K_EB;
static Press eb_press;
static bool eb_armed;
static float mid_eb;
static HaloItem m_eb, m_eb_txt;

// Back on the face (halo_nav_face calls the home screen's enter): next time the gallery starts from the beginning, as
// at boot
static void menu_enter() {
  halo_list_reset(menu);
  m_armed = -1, tt_k = 1;
  halo_spring_set(sc_pos, 0), halo_spring_set(sc_vis, 0);
  for (auto &p : m_press) halo_spring_set(p.s, 0), p.going_down = false;
  halo_spring_set(eb_h, 0), halo_spring_set(eb_press.s, 0), eb_press.going_down = eb_armed = false;
}

static void menu_update(float dt) {
  HaloFinger &f = halo_finger;
  halo_list_update(menu, dt);
  // The edge button: full height at the end of the list, short of it — less by how far is left to scroll (past the
  // end, in the "rubber", full height)
  eb_h.target = halo_clamp01(1 - (menu.scroll - halo_list_min(menu)) / EB_FULL) * EB_FULL;
  const bool scrolling = f.owner == &menu || menu.flinging || menu.back_on;
  if (scrolling || fabsf(eb_h.target - eb_h.x) <= 16 * DP) eb_h.x = eb_h.target, eb_h.v = 0;
  halo_spring_run(eb_h, K_EB, dt);
  // A press on a card (or on the edge button — it is over the list) — the press animation; released — open
  if (f.pressed) {
    const int i = halo_list_hit(menu, f.y0);
    m_armed = i >= 1 ? i - 1 : -1;
    if (m_armed >= 0 && fabsf(f.x0 - CX) > M_ITEM_W / 2 * menu.fx[i].s) m_armed = -1;
    eb_armed = eb_h.x > 60 && f.y0 > EB_BOT - eb_h.x && fabsf(f.x0 - CX) < EB_W / 2;
    if (eb_armed) m_armed = -1;
  }
  if (f.dragging) m_armed = -1, eb_armed = false;
  if (f.tap && m_armed >= 0) open_req = m_armed;
  if (f.tap && eb_armed) open_req = EB_ID;
  for (int i = 0; i < N_ENTRIES; i++) press_update(m_press[i], i == m_armed && f.down, dt);
  press_update(eb_press, eb_armed && f.down, dt);
  if (!f.down) m_armed = -1, eb_armed = false;
  // The top time slides away and shrinks over the first 36 dp of scroll (ScrollAway: a 24 dp shift, down to 0.5)
  tt_k = 1 - halo_clamp01((menu.top - menu.scroll) / (36 * DP));
  sc_pos.target = halo_list_progress(menu);
  halo_spring_run(sc_pos, K_M3_DEFAULT, dt);
  if (menu.moving || f.owner == &menu) sc_idle_ms = halo_ms();
  sc_vis.target = halo_ms() - sc_idle_ms < 2000;
  halo_spring_run(sc_vis, K_SC_VIS, dt);
}

// The top time (gallery, weather): the time_str string. k — 1 in place, 0 — scrolled away (ScrollAway: up by 24 dp,
// down to 0.5); when locked it gives way to the padlock (display.h)
static void time_layout(HaloItem &it, const HaloView &v, float k) {
  const float s = 0.5f + 0.5f * k;
  text_mid(it, t24, time_str, mid_time, CX, TT_Y - 24 * DP * (1 - k), s, 0xC6C6C6, 1, &halo_black);
  it.on_black = true;
  it.alpha = k > 0.02f ? s * (1 - halo_clamp01(ui_lock * 2)) : 0;
  halo_view_commit(it, v);
}

static void menu_layout(const HaloView &v) {
  const HaloListFx &h = menu.fx[0];
  if (menu.moving && v.a > 0 && v.s >= 0.999f) halo_subpixel = true;  // list moving: subpixel letters, else they jitter
  text_mid(m_head, t_title, "Gallery", mid_head, CX, h.top + M_HEAD_H / 2, 1, TEXT, h.a_bg, &halo_black);
  m_head.on_black = true;
  halo_view_commit(m_head, v);
  for (int k = 0; k < N_ENTRIES; k++) {
    const HaloListFx &f = menu.fx[k + 1];
    const Entry &d = ENTRIES[k];
    const bool vis = halo_list_item_visible(menu, k + 1);
    const float s = f.s, h = M_ITEM_H * s, w = M_ITEM_W * s, x0 = CX - w / 2, y0 = f.top;
    const float p = halo_clamp01(m_press[k].s.x), ac = vis ? f.a_c : 0, ix = x0 + 56 * s, iy = y0 + h / 2;
    // Background: a pressed button has a smaller corner radius (the shape "squeezes": 26 dp → 18 dp)
    HaloItem &bg = m_bg[k];
    bg.kind = HI_RRECT, bg.x = CX, bg.y = y0 + h / 2, bg.w = M_ITEM_W, bg.h = M_ITEM_H, bg.scale = s;
    bg.r = 52 + (36 - 52) * p, bg.color = CARD_HI, bg.alpha = vis ? f.a_bg : 0, bg.on_black = true;
    // The icon's circle is opaque over the card; the icon and the text take the content's alpha
    HaloItem &dc = m_disc[k];
    dc.kind = HI_CIRCLE, dc.x = ix, dc.y = iy, dc.r = 32, dc.scale = s, dc.color = d.color, dc.alpha = ac;
    dc.on_black = true;
    text_mid(m_icon[k], ic24, d.icon, mid_icon, ix, iy, s, 0x1B1B1F, ac, &dc);
    text_base(m_title[k], t24, d.title, x0 + 104 * s, y0 + 46 * s, s, TEXT, ac, &bg);
    text_base(m_sub[k], t20, d.sub, x0 + 104 * s, y0 + 80 * s, s, DIM, ac, &bg);
    halo_view_commit(bg, v), halo_view_commit(dc, v), halo_view_commit(m_icon[k], v);
    halo_view_commit(m_title[k], v), halo_view_commit(m_sub[k], v);
  }
  // The edge button: the background fades out below 30 dp of height, the label below 38 dp; a press "squeezes" the
  // corners 46 → 30
  const float eh = eb_h.x, ep = halo_clamp01(eb_press.s.x), e_top = EB_BOT - eh;
  const float e_bg = halo_clamp01((eh - 4 * DP) / (26 * DP)), e_txt = halo_clamp01((eh - 30 * DP) / (8 * DP));
  m_eb.kind = HI_RRECT, m_eb.x = CX, m_eb.y = EB_BOT - eh / 2, m_eb.w = EB_W, m_eb.h = eh, m_eb.r = 46 + (30 - 46) * ep;
  m_eb.scale = 1, m_eb.color = CARD_HI, m_eb.alpha = eh > 1 ? e_bg : 0, m_eb.on_black = true;
  text_mid(m_eb_txt, t24, "More", mid_eb, CX, e_top + fminf(eh, EB_FULL) / 2, 1, TEXT, eh > 1 ? e_txt : 0, &m_eb);
  halo_view_commit(m_eb, v), halo_view_commit(m_eb_txt, v);
  // The top time: on scroll it slides up by 24 dp, shrinks and fades to 0.5 — and disappears
  time_layout(m_time, v, tt_k);
  // Scroll indicator (ScrollIndicator): a 50 dp track, the thumb 0.3..0.7 of its length, 3 dp gaps, round ends
  const float a0 = CY - SC_LEN / 2, size = SC_LEN * constrain(halo_list_visible(menu), 0.3f, 0.7f), gap = 3 * DP;
  const float t0 = a0 + (SC_LEN - size) * halo_clamp01(sc_pos.x), t1 = t0 + size, a = sc_vis.x > 0.01f ? sc_vis.x : 0;
  const float from[3] = {a0, t1 + gap, t0}, to[3] = {t0 - gap, a0 + SC_LEN, t1};  // track before, track after, thumb
  for (int i = 0; i < 3; i++) {
    HaloItem &it = m_sc[i];
    it.kind = HI_RRECT, it.x = SC_X, it.y = (from[i] + to[i]) / 2, it.w = SC_W, it.h = to[i] - from[i], it.r = SC_W / 2;
    it.scale = 1, it.color = i == 2 ? 0xC6C6C6 : 0x333333, it.on_black = true;
    it.alpha = to[i] - from[i] >= SC_W ? a : 0;
    halo_view_commit(it, v);
  }
}

static void menu_draw() {
  halo_item_draw(m_head);
  for (int k = 0; k < N_ENTRIES; k++) {
    halo_item_draw(m_bg[k]), halo_item_draw(m_disc[k]), halo_item_draw(m_icon[k]);
    halo_item_draw(m_title[k]), halo_item_draw(m_sub[k]);
  }
  halo_item_draw(m_eb), halo_item_draw(m_eb_txt);
  halo_item_draw(m_time);
  for (auto &it : m_sc) halo_item_draw(it);
}

// The top time: a new minute — a new string (the item notices by itself that the text changed)
static void clock_tick() {
  static uint32_t checked;
  if (halo_ms() - checked < 250 || !halo_clock_valid()) return;
  checked = halo_ms();
  const time_t now = time(nullptr);
  struct tm t;
  localtime_r(&now, &t);
  if (t.tm_min == clock_m && t.tm_hour == clock_h) return;
  clock_h = t.tm_hour, clock_m = t.tm_min;
  snprintf(time_str, sizeof(time_str), "%d:%02d", clock_h % 12 ? clock_h % 12 : 12, clock_m);  // 12-hour, as in the US
}

static void menu_build() {
  float heights[N_ENTRIES + 1];
  heights[0] = M_HEAD_H;
  for (int i = 0; i < N_ENTRIES; i++) heights[i + 1] = M_ITEM_H;
  // At the end of the list the last card's bottom is 20 px above the full-height edge button
  halo_list_init(menu, heights, N_ENTRIES + 1, 64, EB_BOT - EB_FULL - 20, true);
  mid_head = halo_text_mid(t_title, "Gallery");
  mid_icon = halo_text_mid(ic24, ENTRIES[1].icon);  // all icons share one middle (as in WearKit)
  mid_time = halo_text_mid(t24, "0123456789");
  mid_eb = halo_text_mid(t24, "More");
  K_EB = halo_spring(halo_stiff(400), 1);
}

// ---------- Stubs: the name in the middle ----------
static HaloItem st_title;
static float st_mid;

static const char *st_text;  // the name: of the card or of the edge button

static void stub_enter() {
  st_text = cur < N_ENTRIES ? ENTRIES[cur].title : "More";
  st_mid = halo_text_mid(t_title, st_text);
}
static void stub_layout(const HaloView &v) {
  text_mid(st_title, t_title, st_text, st_mid, CX, CY, 1, TEXT, 1, &halo_black);
  st_title.on_black = true;
  halo_view_commit(st_title, v);
}
static void stub_draw() {
  halo_item_draw(st_title);
}

// ---------- Page dots (PageIndicator): "Pages" and the weather ----------
// 12 px, every 20 px in a row at the bottom edge; the inactive ones white at 0.3 on black, the selected one stretches
// like a "worm" towards its neighbour after the finger (a capsule from dot to dot). A swipe up from the bottom edge (to
// the face) lifts the dots a little, and the selected one stretches up after the finger as a capsule. p — the page
// (fractional while paging)
#define DOT_Y (H - 20.0f)
static void page_dots(HaloItem *dots, HaloItem &worm, HaloItem &pull, int n, float p, const HaloView &v) {
  const float P = halo_nav_pull(), lift = 26 * (1 - expf(-P / 140)), stretch = 30 * (1 - expf(-P / 120));
  const float step = 20, x0 = CX - step * (n - 1) / 2, y = DOT_Y - lift;
  for (int i = 0; i < n; i++) {
    HaloItem &d = dots[i];
    d.kind = HI_CIRCLE, d.x = x0 + i * step, d.y = y, d.r = 6, d.scale = 1, d.color = 0xFFFFFF, d.alpha = 0.3f;
    d.on_black = true;
    halo_view_commit(d, v);
  }
  const float pc = halo_clamp01(p / (n - 1)) * (n - 1);
  const int i0 = (int)pc;
  const float fr = pc - i0, head = fminf(1, fr * 2), tail = fmaxf(0, fr * 2 - 1);
  const float xa = x0 + (i0 + tail) * step, xb = x0 + (i0 + head) * step;
  const bool pulled = stretch > 0.3f;
  worm.kind = HI_RRECT, worm.x = (xa + xb) / 2, worm.y = y, worm.w = xb - xa + 12, worm.h = 12, worm.r = 6;
  worm.scale = 1, worm.color = 0xFFFFFF, worm.alpha = pulled ? 0 : 1, worm.on_black = true;
  halo_view_commit(worm, v);
  const float dx = x0 + lroundf(pc) * step;
  pull.kind = HI_RRECT, pull.x = dx, pull.y = y - stretch / 2, pull.w = 12, pull.h = 12 + stretch, pull.r = 6;
  pull.scale = 1, pull.color = 0xFFFFFF, pull.alpha = pulled ? 1 : 0, pull.on_black = true;
  halo_view_commit(pull, v);
}

// ---------- Pages (the WearKit "Pages" example) ----------
// Pager (HorizontalPagerScaffold + AnimatedPage): the page that leaves shrinks to 0.55 towards the edge it leaves by
// and darkens to 0.5; the threshold is 10 % (there are few pages) or a fling; settling — a 2000/1 spring. At the
// bottom — page dots (PageIndicator): 12 px, every 20 px in a row at the bottom edge, the inactive ones white at 0.3;
// the selected one stretches like a "worm" towards its neighbour right after the finger. Numbers —
// docs/research/notes/dialogs_indicators.md, section 7.
//
// The pages' background is black (in WearKit — a dark full-screen circle 0x15161A). The full-screen circle changed in
// every paging frame: almost the whole screen over the bus again and every pixel darkened, and a dark color in 16 bits
// shifted its hue in steps as it darkened. On black only the disc, the icon, the number and the label change, and they
// fade by themselves (a dim color on black): a paging frame 12.6 → 2.9 ms, bus 53 → 14 %, 0 tears (measurements —
// docs/halo.md, section 7).
#define PG_N 4
static const char *const PG_TITLE[PG_N] = {"Heart rate", "Steps", "Sleep", "Weather"};
static const char *const PG_VALUE[PG_N] = {"72", "6,420", "7:45", "66°"};
static const char *const PG_ICON[PG_N] = {"\uf004", "\uf624", "\uf186", "\uf185"};  // heart, speedometer, moon, sun
static const uint32_t PG_COLOR[PG_N] = {0xFF8BCB, 0x5CF08A, 0xC58AF9, 0xFDD663};
static float pg_mid_t, pg_mid_v, pg_mid_i;
static HaloSpring pg;  // the page (fractional while paging)
static float pg_g0;
static bool pg_drag;
static HaloItem pg_disc[PG_N], pg_icon[PG_N], pg_value[PG_N], pg_title[PG_N], pg_dot[PG_N], pg_worm, pg_pull;

static void pages_build() {
  // pg_mid_v by the digits: the comma and the degree sign don't shift the middle
  pg_mid_t = halo_text_mid(t24, PG_TITLE[0]), pg_mid_v = halo_text_mid(n48, PG_VALUE[2]);
  pg_mid_i = halo_text_mid(ic32, PG_ICON[0]);
}

static void pages_enter() {
  halo_spring_set(pg, 0);
}

static void pages_update(float dt) {
  HaloFinger &f = halo_finger;
  // Sideways — paging (except the strip at the left edge: the back swipe is there)
  if (f.drag_start && f.horiz && !f.owner && f.x0 > 30 * DP && halo_finger_claim(&pg)) pg_g0 = pg.x, pg_drag = true;
  if (pg_drag && f.owner == &pg) {
    if (f.down) {
      const float raw = pg_g0 - (f.x - f.x0) / W;
      pg.x = raw < 0 ? halo_rubber(raw * W) / W : raw > PG_N - 1 ? PG_N - 1 + halo_rubber((raw - PG_N + 1) * W) / W : raw;
      pg.v = -f.vx / W;
    } else {  // released: past 10 % or a fling (400 px/s) — to the neighbour
      const int p = (int)lroundf(pg_g0);
      int to = p;
      const float fr = pg.x - p;
      if (fr > 0.1f || f.vx < -400) to = p + 1;
      if (fr < -0.1f || f.vx > 400) to = p - 1;
      pg.target = constrain(to, 0, PG_N - 1);
      pg_drag = false;
    }
  }
  if (!pg_drag) halo_spring_run(pg, K_PAGER, dt);
}

static void pages_layout(const HaloView &v) {
  const float p = pg.x;
  for (int i = 0; i < PG_N; i++) {
    // The leaving page: scale 1 → 0.55 towards the edge it leaves by, and it darkens to 0.5; f — how far it has left
    const float off = i - p, f = halo_clamp01(fabsf(off)), s = 1 - 0.45f * f;
    const float k = fabsf(off) < 0.999f ? 1 - 0.5f * f : 0;  // brightness (0 — the page is not visible)
    const float pivot = off < 0 ? 0 : W;  // the edge it shrinks towards
    const float cx = pivot + (CX + off * W - pivot) * s;
    auto X = [&](float x) { return cx + (x - CX) * s; };
    auto Y = [&](float y) { return CY + (y - CY) * s; };
    HaloItem &dc = pg_disc[i];  // the icon's disc — the page color at 0.25 (on black, just a dim color)
    dc.kind = HI_CIRCLE, dc.x = X(CX), dc.y = Y(ry(150)), dc.r = 46, dc.scale = s, dc.color = PG_COLOR[i];
    dc.alpha = k * 0.25f, dc.on_black = true;
    text_mid(pg_icon[i], ic32, PG_ICON[i], pg_mid_i, X(CX), Y(ry(150)), s, PG_COLOR[i], k, &dc);
    text_mid(pg_value[i], n48, PG_VALUE[i], pg_mid_v, X(CX), Y(ry(250)), s, TEXT, k, &halo_black);
    text_mid(pg_title[i], t24, PG_TITLE[i], pg_mid_t, X(CX), Y(ry(318)), s, DIM, k, &halo_black);
    halo_view_commit(dc, v), halo_view_commit(pg_icon[i], v);
    halo_view_commit(pg_value[i], v), halo_view_commit(pg_title[i], v);
  }
  page_dots(pg_dot, pg_worm, pg_pull, PG_N, p, v);
}

static void pages_draw() {
  for (int i = 0; i < PG_N; i++) {
    halo_item_draw(pg_disc[i]), halo_item_draw(pg_icon[i]);
    halo_item_draw(pg_value[i]), halo_item_draw(pg_title[i]);
  }
  for (auto &d : pg_dot) halo_item_draw(d);
  halo_item_draw(pg_worm), halo_item_draw(pg_pull);
}

#include "weather.h"  // the "Weather" screen (the weather from the mockup design/weather_mockup.webp)
#include "face.h"     // the watch face (from the mockup design/face_mockup.webp)
#include "display.h"  // the Display screen: brightness, the BOOT button turns the screen off, PWR — the lock
#include "battery.h"  // the Battery screen: level, charging, a 24-hour graph; the history is kept in flash
#include "music.h"    // music: tracks in a flash partition, an IMA ADPCM decoder, sound through Halo
#include "player.h"   // the Music screen: the WearKit player on Halo
#include "power.h"    // Always On and sleep: 15 s with no touch or motion — a dim clock, asleep till the next minute
#include "settings.h" // settings: sections (Display) and storage in flash

// ---------- Frame ----------
// The gesture to the face suits how the screen moves: the pagers with dots (Pages, Weather) — up from the bottom edge,
// like back from the weather over the face; Settings — both, but only from the very edge (down — from the top 90 px,
// up — from the bottom 70), the rest scrolls the list; the stubs — both; the gallery itself — only down from the top
// edge
static const HaloScreen MENU = {menu_enter, menu_update, menu_layout, menu_draw};
static const HaloScreen PAGES = {pages_enter, pages_update, pages_layout, pages_draw, false, HALO_HOME_UP};
static const HaloScreen STUB = {stub_enter, nullptr, stub_layout, stub_draw, false, HALO_HOME_BOTH};
static const HaloScreen FACE = {nullptr, face_update, face_layout, face_draw};

static void update(float dt) {
  halo_finger_update();  // the finger — once a frame, first
  power_tick(dt);        // Always On, sleep, BOOT — before the face: in Always On the digits change without rolling
  clock_tick();
  face_tick(dt);  // the face's time, date and animations — every frame, even while the gallery covers it
  display_tick(dt);     // brightness (smoothly) and the lock — wherever we are
  player_tick(dt);      // music and the player's animations — it plays with the screen closed too
  if (pw_mode == PW_AOD) return power_layout();  // Always On: only the dim date and clock
  if (cmd_open >= 0) open_req = cmd_open, cmd_open = -1;
  if (open_req >= 0 && halo_nav_at_home()) {  // open: the Android 16 transition
    cur = open_req;
    halo_nav_open(cur == 0 ? PAGES : cur == 2 ? PLAYER : cur == 3 ? WEATHER : cur == 4 ? SETTINGS : STUB);
  }
  open_req = -1;
  halo_nav_update(dt);  // swipes to the face and back, transitions, the screens' update and layout
  display_overlay_layout();  // the lock hint — on top of everything
}

static void draw() {  // both cores, each its own part of the batch of rows
  if (pw_mode == PW_AOD) return power_draw();
  halo_nav_draw();
  display_overlay_draw();
}

void setup() {
  K_M3_DEFAULT = halo_spring(HALO_M3_DEFAULT);
  K_PRESS = halo_spring(0.222f / 3, 0.70f);  // press: 3 times faster than expressive fast (stiffness × 9)
  K_RELEASE = halo_spring(HALO_M3X_SLOW);    // release — slow, with a slight bounce
  K_SC_VIS = halo_spring(halo_stiff(400), 1);
  K_PAGER = halo_spring(HALO_M3_PAGER);
  menu_build();
  pages_build();
  weather_build();
  settings_load();  // brightness — from flash
  face_build();
  display_build();
  battery_load();   // the battery history — from flash
  battery_build();
  music_begin();    // tracks — from a flash partition (tools/halo_music.py)
  player_build();
  settings_build();
  halo_nav_begin(MENU);  // home is the menu; the back command goes back
  halo_nav_face(FACE);   // under it — the face: the app starts on it
  halo_command("open", [](const char *a) { cmd_open = constrain(atoi(a), 0, EB_ID); });
  halo_command("page", [](const char *a) { pg.target = constrain(atoi(a), 0, PG_N - 1); });
  HaloConfig cfg;
  cfg.name = "HaloWatch";
  cfg.brightness = dp_start_level();  // the saved brightness (or the lowest, if locked) — from the first frame
  halo_begin(update, draw, cfg);
  start_clock();         // the time — from the board's clock (or random until it is set)
  halo_command("time", cmd_time);
  power_build();         // the motion sensor (wakes the board when it is picked up) and the aod, idle, sleep commands
  Serial.println("setup done");
}

void loop() {
  halo_loop();
  settings_save_poll();  // brightness — to flash (not from the frame task)
  battery_poll();        // battery level every 5 s, the history — to flash
}
