// Halo's UI layer: navigation as in Wear OS 6 — the main screen and a screen opened over it.
//
// The numbers are from AmoledWear (wear_nav.cpp, docs/research/notes/motion_tokens.md):
//   open (Android 16, PredictiveBackNavHost): the new one — slides in from W/2 (300/0.8), scales from 0.8 (500/1),
//   fades in (1500/1); the main one — scales to 0.85 (150/1), slides to −W/2 (200/0.8), dims to 0.6 (1400/1);
//   back — a swipe from the left edge (30 dp): the finger drives the progress; the leaving screen on top slides away
//   by W and shrinks to 0.8, the main one comes out from under it from −W/2, from 0.8 and from 0.5 brightness;
//   released past halfway or flung at 800 dp/s — finished by a 1500/1 spring, otherwise back.
//
// In AmoledWear both screens are snapshots in PSRAM during a transition (the finished picture is shifted and scaled,
// ~13 ms per frame, and the transition starts 3–5 frames late, while the new screen is drawn into its snapshot). Here
// there are no snapshots: each screen places its items through a "view" (HaloView: offset, scale around the middle,
// brightness) and is drawn live — the transition starts in the same frame, and, as always with Halo, only what has
// changed goes to the bus. As with a snapshot:
//   * the main one, shrunk, keeps the panel's shape — after it everything outside its rectangle with rounded corners
//     is painted black (halo_clip_rrect);
//   * under the new one — a black "panel" of its size: transparent while the new one fades in, then opaque.
//
// The watch face is under everything (halo_nav_face): the main screen is above it, and the transition between them is
// like Fade for a screen over the face (one spring p: 0 — face, 1 — main). A swipe up on the face: p = finger travel
// / 280, the face moves up by 70·p, shrinks towards 0.92 and fades out over the first half of the way; over the second
// the main one comes from below (70·(1 − p) → 0), shrinking from 1.08 to 1, and fades in. A swipe down from the main
// screen's top edge — the same, mirrored: the main one goes down, the face comes from above. The two are never visible
// at once, and the main one never travels the whole way: it used to slide in over the full screen height, and what was
// beyond its edge (the header of a feed scrolled to the end) rode over the face.
// A screen opened on the main one has its own gesture (HaloScreen::home): down from the top edge — the same, up from
// the bottom edge — mirrored (the screen goes up, the face comes from below, the page dots stretch — as going back
// from Weather over the face).
// Arriving at the face closes the opened screen, and the main one starts over (its enter).
//
// A screen right over the face (halo_nav_face_open): one spring q (0 — face, 1 — screen), and the view of each of the
// two from q — its own for each transition (HALO_FX_*). The back gesture from the bottom runs the same transition by
// the finger: q = 1 − travel/280, and the content also follows the finger a little (a quarter of the travel — springs
// back on release). Both have a black background, so neither a black panel under the screen, nor clipping, nor
// redrawing the whole screen is needed: the items themselves report where they changed — only they go to the bus.
#include "halo_internal.h"

#pragma GCC optimize("O3", "fast-math")

#define CX HALO_CX
#define CY HALO_CY

// The black "panel" (the screen's rectangle with rounded corners) — under an opened screen and a screen over the face
static void panel_item(HaloItem &it) {
  it.kind = HI_RRECT, it.color = 0, it.alpha = 0, it.w = HALO_W, it.h = HALO_H, it.r = HALO_CORNER;
}
// Half-width of such a panel at scale s, dy from its middle vertically; −1 — the row misses it
static float panel_half(float s, float dy) {
  const float hw = HALO_W / 2.0f * s, hh = HALO_H / 2.0f * s, r = HALO_CORNER * s;
  dy = fabsf(dy);
  if (dy >= hh) return -1;
  const float q = dy - (hh - r);
  return q <= 0 ? hw : hw - r + halo_sqrt(fmaxf(0, r * r - q * q));
}

enum { V_HOME, V_TOP, V_OPEN, V_BACK };
// The screen stack: scr[0] — the main one, scr[1..depth] — opened over it (from the main one, from an opened one — up
// to NAV_MAX). The Android 16 transition and the back swipe are always between the top two: scr[depth − 1] ("lower",
// view v_home) and scr[depth] (view v_top); back goes one level down. The rest are hidden meanwhile
#define NAV_MAX 4
static HaloScreen scr[NAV_MAX + 1];
static int depth;
static int view = V_HOME;
static bool back_drag, clip, settle_frame;
static volatile bool cmd_back;
static float back_zone = 60;
static HaloSpring t_slide, t_scale, t_fade, t_oscale, t_oslide, t_ofade, back_p;
static HaloSpringK K_IN_SLIDE, K_IN_SCALE, K_IN_FADE, K_OUT_SCALE, K_OUT_SLIDE, K_OUT_FADE, K_DONE;
static struct {
  float nx, ns, na, ox, os, oa;  // opened (n) and main (o): offset, scale, brightness
} T;
static HaloView v_home, v_top;
static HaloItem cover;  // black panel under the opened screen (in a transition)
static bool hide_under; // the opened screen is opaque this frame — the main one under it is not drawn
static int nav_owner;   // "owner" of the back gesture (the address for halo_finger_claim)

// The watch face under everything
static HaloScreen face;
static bool has_face, sheet_drag;
static bool sheet_in;  // transition to the main screen (the face leaves); false — to the face
static bool main_seen;  // main was visible since we came to the face (on arrival — close and back to the start)
static float sheet_dir = 1;  // 1 — to main upwards (to the face — down), −1 — to the face upwards (gesture from below)
static HaloSpring sheet = {1, 0, 1};  // 0 — face, 1 — main
static HaloSpring sheet_pull;  // gesture to the face from the bottom: how far it is pulled, px (page dots)
static float sheet_g0, face_zone = 90;
static volatile int cmd_face = -1;
static int sheet_owner;
static HaloView v_face;

// A screen over the face
#define OVER_ZONE 70.0f     // back gesture — a swipe up started below H − 70
#define OVER_TRAVEL 280.0f  // this many px of finger travel up — the whole way to the face
const char *const HALO_FX_NAME[HALO_FX_COUNT] = {"Zoom", "Fade", "Slide"};
static HaloScreen over;
static bool over_on, over_drag, over_closing;
static uint8_t over_fx;
static float over_x, over_y, over_s;  // where it was opened from: the item's center and its size relative to the screen
static HaloSpring over_q, over_pull;  // 0 — face, 1 — screen; how far it is pulled from the bottom, px
static HaloSpringK K_OVER_IN, K_OVER_OUT, K_PULL;
static int over_owner;
static HaloView v_over;
static HaloItem over_cover;  // Zoom: a black "card" (panel) under the screen — the face doesn't show through it

void halo_view_commit(HaloItem &it, const HaloView &v) {
  it.x = halo_view_x(v, it.x), it.y = halo_view_y(v, it.y);
  it.scale *= v.s, it.alpha *= v.a;
  if (v.over && v.a < 0.999f) it.on_black = false, it.on = nullptr;  // under a screen: not black, not a solid color
  halo_item_commit(it);
}

void halo_nav_begin(const HaloScreen &h) {
  scr[0] = h;
  K_IN_SLIDE = halo_spring(halo_stiff(300), 0.8f);
  K_IN_SCALE = halo_spring(halo_stiff(500), 1);
  K_IN_FADE = halo_spring(halo_stiff(1500), 1);
  K_OUT_SCALE = halo_spring(halo_stiff(150), 1);
  K_OUT_SLIDE = halo_spring(halo_stiff(200), 0.8f);
  K_OUT_FADE = halo_spring(halo_stiff(1400), 1);
  K_DONE = halo_spring(halo_stiff(1500), 1);
  panel_item(cover);
  halo_command("back", [](const char *) { cmd_back = true; });
}

void halo_nav_open(const HaloScreen &s) {
  if ((view != V_HOME && view != V_TOP) || depth >= NAV_MAX) return;
  if (has_face && !sheet_drag && sheet.target == 1) halo_spring_set(sheet, 1);  // main still arriving — in place now
  HaloScreen &top = scr[++depth];
  top = s;
  if (top.enter) top.enter();
  const void *owner = halo_finger.owner;  // this frame's finger is not for it
  halo_finger.owner = &nav_owner;
  if (top.update) top.update(0);
  halo_finger.owner = owner;
  t_slide = t_scale = t_fade = t_oscale = t_oslide = t_ofade = {0, 0, 1};
  view = V_OPEN;
}

void halo_nav_back() {
  cmd_back = true;
}

void halo_nav_back_zone(float x) {
  back_zone = x;
}

bool halo_nav_at_home() {  // the main one is in place or already heading there (released) and visible
  return view == V_HOME && (!has_face || (!sheet_drag && sheet.target == 1 && sheet.x > 0.5f));
}

void halo_nav_face(const HaloScreen &f, float zone) {
  face = f, has_face = true, face_zone = zone;
  halo_spring_set(sheet, 0);
  K_OVER_IN = halo_spring(0.45f, 0.9f);  // open: ~0.45 s, almost no overshoot
  K_OVER_OUT = halo_spring(0.38f, 1);    // close (with the finger's velocity)
  K_PULL = halo_spring(0.3f, 1);
  panel_item(over_cover);
  if (face.enter) face.enter();
  halo_command("face", [](const char *a) { cmd_face = strstr(a, "off") ? 1 : 0; });
}

void halo_nav_to_face(bool f) {
  cmd_face = f ? 0 : 1;
}

bool halo_nav_on_face() {
  return has_face && !over_on && !sheet_drag && sheet.x == 0 && sheet.target == 0;
}

void halo_nav_face_open(const HaloScreen &s, uint8_t fx, float x, float y, float w, float h) {
  if (!halo_nav_on_face()) return;
  over = s, over_on = true, over_fx = fx < HALO_FX_COUNT ? fx : 0, over_closing = false, over_drag = false;
  over_x = x, over_y = y, over_s = fmaxf(w / HALO_W, h / HALO_H);
  halo_spring_set(over_q, 0), halo_spring_set(over_pull, 0);
  over_q.target = 1;
  if (over.enter) over.enter();
  const void *owner = halo_finger.owner;  // this frame's finger (the press on the item) is not for it
  halo_finger.owner = &over_owner;
  if (over.update) over.update(0);
  halo_finger.owner = owner;
}

float halo_nav_pull() {
  return fmaxf(0, over_on ? over_pull.x : sheet_pull.x);
}

// A screen over the face: back gesture from the bottom, springs; true — the screen is open or being dragged by the
// finger (the finger belongs to it), false — it is gone or already closing (the finger goes to the face and the
// gallery, though the screen is still playing out its close)
static bool over_update(float dt) {
  if (!over_on) return false;
  HaloFinger &f = halo_finger;
  // The back gesture — only while the screen is open or opening. A closing one (released, settling on its spring)
  // takes no gestures: otherwise a swipe from the bottom right after "back" (meant to open the gallery) grabbed it as a
  // new "back", set the travel from the finger as if from the open screen — and the weather screen showed again for a
  // split second
  const bool open = over_q.target > 0.5f;
  if (open && f.drag_start && !f.horiz && f.y < f.y0 && f.y0 > HALO_H - OVER_ZONE && !over_drag &&
      halo_finger_claim(&over_owner))
    over_drag = over_closing = true;
  if (cmd_back) {
    cmd_back = false;
    if (!over_drag) over_closing = true, over_q.target = 0;
  }
  if (over_drag) {
    if (f.down && f.owner == &over_owner) {  // the transition follows the finger
      const float d = fmaxf(0, f.y0 - f.y);
      over_pull.x = d, over_pull.v = -f.vy, over_pull.target = 0;
      over_q.x = 1 - halo_clamp01(d / OVER_TRAVEL), over_q.v = f.vy / OVER_TRAVEL;
    } else {  // released: past a third of the way or flung up faster than 700 px/s — close, otherwise back
      over_drag = false;
      over_q.target = over_q.x < 0.67f || f.vy < -700 ? 0 : 1;
    }
  }
  if (!over_drag) {
    halo_spring_run(over_q, over_q.target > 0.5f ? K_OVER_IN : K_OVER_OUT, dt);
    halo_spring_run(over_pull, K_PULL, dt);
  }
  const bool rest = !over_drag && over_q.x == over_q.target;
  if (rest && over_q.x == 1) {
    over_closing = false;
    if (over_pull.x == 0 && over.update) over.update(dt);  // the screen's finger and springs — only when it is in place
  }
  if (rest && over_q.x == 0 && over_pull.x == 0) {  // closed: hide and forget
    if (over.layout) over.layout({0, 0, 1, 0});
    over = {}, over_on = false;
  }
  return over_on && (over_drag || over_q.target > 0.5f);  // closing — the finger already goes to the face and gallery
}

// The views of the face (vf) and of the screen above it (vo) from the transition spring
static void over_views(HaloView &vf, HaloView &vo) {
  const float q = over_q.x, lift = 0.25f * over_pull.x;
  switch (over_fx) {
    case HALO_FX_ZOOM: {
      // The screen grows out of the item (scale from its size, center from its center) and fades in over the first
      // third; the face fades out under it. Back — the same path in reverse, but the face fades in earlier: it is
      // visible while being pulled. Under the screen — a black panel of its size (over_cover): the screen is an opaque
      // card, not labels over the face's digits. The face is not scaled: it used to also "zoom in" on the item (up to
      // 1.35), but huge digits with scale are the most expensive thing in a frame: the face 1.2 times larger — opening
      // frames at 16 ms per core, and tearing
      const float s = over_s + (1 - over_s) * q;
      vo = {(over_x - CX) * (1 - q), (over_y - CY) * (1 - q) - lift, s, halo_clamp01(q * 3), true};
      vf = {0, 0, 1, halo_clamp01(1 - q / (over_closing ? 0.65f : 0.35f))};
      break;
    }
    case HALO_FX_FADE: {
      // Material fade through: the old one fades out over the first 35 %, the new one fades in after it, growing from
      // 0.92; they are never visible at once. Back — one continuous motion up along q (both following the finger and
      // after it): the screen goes up by T·(1 − q), shrinks towards 0.92 and fades out over the first half of the way;
      // over the second the face comes from below at the same speed (T·q → 0), shrinks from 1.08 to 1 and fades in —
      // the same numbers, mirrored. T = 70 px: the content follows the finger for a quarter of its travel. They do not
      // overlap with the screen: scaling the huge digits over the black background fits in a frame
      if (!over_closing) {
        const float k = halo_clamp01((q - 0.35f) / 0.65f);
        vo = {0, -lift, 0.92f + 0.08f * k, k, true};
        vf = {0, 0, 1, halo_clamp01(1 - q / 0.35f)};
      } else {
        const float T = 0.25f * OVER_TRAVEL, k = halo_clamp01((q - 0.5f) / 0.5f), kf = halo_clamp01((0.5f - q) / 0.5f);
        vo = {0, -(1 - q) * T, 0.92f + 0.08f * k, k, true};
        vf = {0, q * T, 1 + 0.08f * (1 - kf), kf};
      }
      break;
    }
    default: {  // HALO_FX_SLIDE: everything moves up by 0.3 of the screen — both on open and on back (in the finger's
      // direction); as with fade through, they are never visible at once: the old one fades out, then the new one in
      const float D = HALO_H * 0.3f;
      if (!over_closing) {
        vo = {0, (1 - q) * D, 1, halo_clamp01((q - 0.4f) / 0.6f), true};
        vf = {0, -q * D, 1, halo_clamp01(1 - q / 0.4f)};
      } else {
        vo = {0, -(1 - q) * D, 1, halo_clamp01((q - 0.5f) / 0.5f), true};
        vf = {0, q * D, 1, halo_clamp01((0.5f - q) / 0.5f)};
      }
      break;
    }
  }
  // The last fraction of a percent of scale is invisible, but scaled drawing costs many times more: near 1 — exactly 1
  if (fabsf(vo.s - 1) < 0.006f) vo.s = 1;
  if (fabsf(vf.s - 1) < 0.006f) vf.s = 1;
  // The face is already (or still) invisible, or there is a black card under the screen — black is under it: fade by a
  // dimmed color, not by blending (many times cheaper)
  over_cover.alpha = 0;
  if (over_fx == HALO_FX_ZOOM && vf.a > 0) {
    // the card is opaque already by 1/6 of the way, while it is small: a translucent black panel means blending every
    // pixel under it (a large one — 10 ms per frame), an opaque one is a fill, and the face under it isn't drawn at all
    over_cover.x = CX + vo.x, over_cover.y = CY + vo.y, over_cover.scale = vo.s;
    over_cover.alpha = over_closing ? vo.a : halo_clamp01(q * 6);
  }
  if (vf.a <= 0 || over_cover.alpha > 0) vo.over = false;
}

// Arrived at the face: close the screen opened on the main one, the main one back to the start (its enter): next time
// it opens as if for the first time. Going back by the left-edge gesture from an opened screen, on the contrary, leaves
// the main one where it was
static void face_arrived() {
  if (!main_seen) return;
  main_seen = false;
  if (view != V_HOME) {
    for (; depth > 0; depth--)
      if (scr[depth].layout) scr[depth].layout({0, 0, 1, 0});
    view = V_HOME, back_drag = false;
  }
  if (scr[0].enter) scr[0].enter();
}

// The gesture from the main screen to the face: 1 — a swipe down from the top edge, −1 — up from the bottom edge, 0 —
// not it. Which one — set by the screen opened on the main one or by the main one itself (HaloScreen::home; 0 — down).
// Only from the very edge: for a list the rest of the screen is scrolling
static float home_gesture(const HaloFinger &f) {
  uint8_t g = scr[depth].home;
  if (!g) g = HALO_HOME_DOWN;
  if (g & HALO_HOME_DOWN && f.y > f.y0 && f.y0 < face_zone) return 1;
  if (g & HALO_HOME_UP && f.y < f.y0 && f.y0 > HALO_H - OVER_ZONE) return -1;
  return 0;
}

// The face and the main screen above it: gesture, settling; true — the finger may be given to the main one (its
// update may be called): it is in place or heading there after release. While the main one is dragged by the finger —
// no, but once released the next touch already belongs to it: the feed can be scrolled while it is still settling
// and bouncing (otherwise swipes in those ~0.4 s were lost)
static bool sheet_update(float dt) {
  HaloFinger &f = halo_finger;
  const bool up = sheet.target > 0.5f;
  const bool here = view == V_HOME || view == V_TOP;  // not in the middle of an Android 16 transition between them
  // Up on the face (from anywhere); from the main screen or a screen opened on it — its gesture
  if (f.drag_start && !f.horiz && here && !sheet_drag) {
    const float dir = up ? home_gesture(f) : f.y < f.y0 ? 1 : 0;
    if (dir != 0 && halo_finger_claim(&sheet_owner)) {
      // Caught mid-way by a motion in the same direction — the transition goes on (forward or back) without a jump. In
      // the other one (left Weather upwards and right away swiped up to the gallery) — the previous one is finished at
      // once, the new one starts from rest
      if (sheet.x != sheet.target && dir != sheet_dir) {
        halo_spring_set(sheet, sheet.target), halo_spring_set(sheet_pull, 0);
        if (sheet.x == 0) face_arrived();
      }
      // The direction is decided only at rest: caught mid-way, the scale of whoever is visible now doesn't jump
      if (sheet.x == sheet.target) sheet_in = sheet.x < 0.5f, sheet_dir = dir;
      sheet_drag = true, sheet_g0 = sheet.x;
      // The screen over the face was still closing — close it at once: the new gesture is about something else.
      // (Known: it is forgotten only by the next frame's over_update, so in this frame's layout the face is still
      // placed by the closed screen's transition — at rest — and not by this gesture: one frame, a few pixels)
      if (over_on) halo_spring_set(over_q, 0), halo_spring_set(over_pull, 0);
    }
  }
  if (cmd_face >= 0) {
    if (here && !sheet_drag) {
      if (sheet.x == sheet.target) {  // from rest; mid-way — the same transition forward or back
        sheet_in = cmd_face == 1;
        sheet_dir = cmd_face == 0 && view == V_TOP && scr[depth].home == HALO_HOME_UP ? -1 : 1;
      }
      sheet.target = cmd_face;
    }
    cmd_face = -1;
  }
  if (sheet_drag) {
    if (f.down && f.owner == &sheet_owner) {  // by the finger: 280 px travel, as in the back gesture over the face
      const float d = (f.y0 - f.y) * sheet_dir;  // px towards the main one
      sheet.x = halo_clamp01(sheet_g0 + d / OVER_TRAVEL), sheet.v = -f.vy * sheet_dir / OVER_TRAVEL;
      sheet_pull = {sheet_dir < 0 ? fmaxf(0, f.y0 - f.y) : 0, -f.vy, 0};
    } else {  // released: a fling over 700 px/s — where flung, otherwise — past a third of the way from the start
      sheet_drag = false;
      const float u = -f.vy * sheet_dir;  // velocity towards the main one, px/s
      sheet.target = u > 700 ? 1 : u < -700 ? 0 : sheet_in ? (sheet.x > 0.33f ? 1 : 0) : (sheet.x < 0.67f ? 0 : 1);
    }
  }
  if (!sheet_drag) {
    halo_spring_run(sheet, sheet.target > 0.5f ? K_OVER_IN : K_OVER_OUT, dt);  // the same as Fade's
    halo_spring_run(sheet_pull, K_PULL, dt);
  }
  if (sheet.x > 0) main_seen = true;
  const bool rest = !sheet_drag && sheet.x == sheet.target;
  if (rest && sheet.x == 0) {
    face_arrived();
    if (face.update) face.update(dt);  // the face's finger and springs — only when it is in place
  }
  return !sheet_drag && sheet.target == 1;
}

void halo_nav_update(float dt) {
  HaloFinger &f = halo_finger;
  const bool main_on = !has_face || (!over_update(dt) && sheet_update(dt));
  if (!main_on && !over_on) cmd_back = false;  // on the face "back" leads nowhere: don't keep it for the next screen
  if (main_on) switch (view) {
    case V_HOME:
      cmd_back = false;
      if (scr[0].update) scr[0].update(dt);  // may open a screen (halo_nav_open) — then below it is already V_OPEN
      break;
    case V_TOP: {
      bool go = f.drag_start && f.horiz && f.x > f.x0 && f.x0 < back_zone && halo_finger_claim(&nav_owner);
      if (cmd_back) cmd_back = false, go = true;
      if (go) {
        back_drag = f.owner == &nav_owner && f.down;
        back_p = {0, 0, back_drag ? 0.0f : 1.0f};
        view = V_BACK;
        break;
      }
      if (scr[depth].update) scr[depth].update(dt);  // may open one more on top — then it is already V_OPEN
      break;
    }
    case V_OPEN:
      halo_spring_run(t_slide, K_IN_SLIDE, dt), halo_spring_run(t_scale, K_IN_SCALE, dt);
      halo_spring_run(t_fade, K_IN_FADE, dt), halo_spring_run(t_oscale, K_OUT_SCALE, dt);
      halo_spring_run(t_oslide, K_OUT_SLIDE, dt), halo_spring_run(t_ofade, K_OUT_FADE, dt);
      if (fabsf(t_slide.x - 1) < 0.002f && fabsf(t_slide.v) < 0.05f && fabsf(t_scale.x - 1) < 0.002f) view = V_TOP;
      break;
    case V_BACK:
      if (back_drag) {
        if (f.down) {
          back_p.x = halo_clamp01((f.x - f.x0) / (HALO_W - f.x0)), back_p.v = 0;
        } else {  // released: past halfway or flung faster than 800 dp/s — back, otherwise return
          back_drag = false;
          back_p.target = back_p.x > 0.5f || f.vx > 1600 ? 1 : 0;
          back_p.v = f.vx / HALO_W;
        }
      }
      if (!back_drag) halo_spring_run(back_p, K_DONE, dt);
      if (!back_drag && fabsf(back_p.x - back_p.target) < 0.002f && fabsf(back_p.v) < 0.05f) {
        if (back_p.target > 0.5f) {  // closed the top one: hide it, go one level down
          if (scr[depth].layout) scr[depth].layout({0, 0, 1, 0});
          depth--;
        }
        view = depth ? V_TOP : V_HOME;
      }
      break;
  }
  // The screens' views in this frame
  const HaloView id{}, hidden = {0, 0, 1, 0};
  clip = false;
  if (view == V_OPEN) {
    T.nx = (1 - t_slide.x) * HALO_W / 2, T.ns = fminf(1, 0.8f + 0.2f * t_scale.x), T.na = halo_clamp01(t_fade.x);
    T.ox = -t_oslide.x * HALO_W / 2, T.os = 1 - 0.15f * t_oscale.x, T.oa = 1 - 0.4f * halo_clamp01(t_ofade.x);
  } else if (view == V_BACK) {
    const float p = halo_clamp01(back_p.x);
    T.nx = p * HALO_W, T.ns = 1 - 0.2f * p, T.na = 1;
    T.ox = -(1 - p) * HALO_W / 2, T.os = 0.8f + 0.2f * p, T.oa = 0.5f + 0.5f * p;
  }
  if (view == V_OPEN || view == V_BACK) {
    v_home = {T.ox, 0, T.os, T.oa};
    v_top = {T.nx, 0, T.ns, T.na, true};
    clip = true;
    cover.x = CX + T.nx, cover.y = CY, cover.scale = T.ns;
    // The black panel under the opened screen is opaque already by a quarter of its fade-in: a translucent one means
    // blending every pixel under it (and under it is the shrunk main screen with cards): 2–4 ms per core, Settings had
    // 22 ms frames. An opaque one is a fill, the main one under it isn't drawn, and the opened screen's items fade by a
    // dimmed color on black
    cover.alpha = view == V_OPEN && scr[depth].opaque && T.na < 0.999f ? 0 : halo_clamp01(T.na * 4);
    hide_under = cover.alpha >= 0.999f;
    if (hide_under) v_top.over = false;
    halo_damage_all();  // the shrunk main is clipped to the panel's shape — just redraw it all (it all changes anyway)
    settle_frame = true;
  } else {
    v_home = view == V_HOME ? id : hidden;
    v_top = view == V_TOP ? id : hidden;
    cover.alpha = 0, hide_under = false;
    if (settle_frame) halo_damage_all(), settle_frame = false;  // the frame after a transition — from scratch
  }
  // The face and the main screen along p (0 — face, 1 — main): the one we leave fades out over the first half of the
  // way and shrinks towards 0.92, the one we go to fades in over the second, shrinking from 1.08 to 1 (like Fade back).
  // Both follow the finger for a quarter of its travel: to the main one — up, to the face — down. Both have a black
  // background, and they are never visible together — no black panel under the main one, no redrawing of the whole
  // screen: the items themselves report where they changed
  if (has_face) {
    const float p = sheet.x, T = 0.25f * OVER_TRAVEL, oy = sheet_dir * (1 - p) * T;  // sheet_dir < 0 — mirrored
    if (p <= 0.0005f) {
      v_face = id, v_home = v_top = hidden;
    } else if (p >= 0.9995f) {
      v_face = hidden, v_home.y += oy, v_top.y += oy;
    } else {
      const float kf = halo_clamp01(1 - p / 0.5f), km = halo_clamp01((p - 0.5f) / 0.5f);  // face / main visible
      float sf = sheet_in ? 0.92f + 0.08f * kf : 1 + 0.08f * (1 - kf);
      float sm = sheet_in ? 1 + 0.08f * (1 - km) : 0.92f + 0.08f * km;
      if (fabsf(sf - 1) < 0.006f) sf = 1;  // last fractions of a percent of scale are unseen, but scaling costs more
      if (fabsf(sm - 1) < 0.006f) sm = 1;
      v_face = {0, -sheet_dir * p * T, sf, kf};
      for (HaloView *v : {&v_home, &v_top}) v->y += oy, v->s *= sm, v->a *= km, v->over = false;
    }
    if (p != sheet.target || sheet_drag || sheet_pull.x != 0) halo_subpixel = true, settle_frame = true;
    if (over_on) {  // a screen over the face (the gallery is below meanwhile)
      over_views(v_face, v_over);
      if (over_drag || over_q.x != over_q.target || over_pull.x != 0) halo_subpixel = true;
    }
    if (face.layout) face.layout(v_face);
  }
  // v_home — to the lower of the top two (on the main screen — to the main one itself), v_top — to the upper one
  if (depth == 0) {
    if (scr[0].layout) scr[0].layout(v_home);
  } else {
    if (scr[depth - 1].layout) scr[depth - 1].layout(v_home);
    if (scr[depth].layout) scr[depth].layout(v_top);
  }
  if (over_on && over.layout) over.layout(v_over);
  if (!over_on) over_cover.alpha = 0;
  halo_item_commit(over_cover);
  halo_item_commit(cover);
}

// The band is entirely under the black panel c: both its edge rows are inside the panel across the band's whole width
static bool band_under(const HaloItem &c) {
  for (int k = 0; k < 2; k++) {
    const float y = k ? hb.y + hb.rows - 0.5f : hb.y + 0.5f, h = panel_half(c.scale, y - c.y);
    if (h < 0 || hb.x0 < c.x - h || hb.x1 + 1 > c.x + h) return false;
  }
  return true;
}

void halo_nav_draw() {
  // The face — only in the rows the main one doesn't cover entirely; under the main one — a black panel. Under the
  // screen's black card (Zoom) too: where it covers the whole row, neither the face nor the card itself is drawn
  const bool card = over_cover.shown && over_cover.alpha >= 0.999f;
  const bool under = card && band_under(over_cover);
  if (has_face && !under) {
    // Under the opaque card the face in this band is drawn only left and right of what the card covers in all of the
    // band's rows (by the row farthest from the card's center): huge digits behind the card are wasted work
    const int x0 = hb.x0, x1 = hb.x1;
    float hc = -1;
    if (card) {
      const float dm = fmaxf(fabsf(hb.y + 0.5f - over_cover.y), fabsf(hb.y + hb.rows - 0.5f - over_cover.y));
      hc = panel_half(over_cover.scale, dm);
    }
    const int c0 = (int)(over_cover.x - hc) + 1, c1 = (int)(over_cover.x + hc) - 1;  // covered entirely
    if (hc > 2 && c0 < c1) {
      if (c0 > x0) hb.x1 = min(x1, c0 - 1), face.draw ? face.draw() : (void)0, halo_item_draw(over_cover);
      if (c1 < x1) hb.x0 = max(x0, c1 + 1), hb.x1 = x1, face.draw ? face.draw() : (void)0, halo_item_draw(over_cover);
      hb.x0 = x0, hb.x1 = x1;
    } else {
      if (face.draw) face.draw();
      halo_item_draw(over_cover);
    }
  }
  if (over_on && over.draw) over.draw();  // the screen over the face
  // Under an opaque opened screen the main one is not visible: draw it only left of the opened screen's panel in all
  // rows of the band (its left edge — by the band's row farthest from the middle), like slide_draw in AmoledWear
  const int x0 = hb.x0, x1 = hb.x1;
  if (hide_under) {
    const float dm = fmaxf(fabsf(hb.y + 0.5f - CY), fabsf(hb.y + hb.rows - 0.5f - CY)), h = panel_half(T.ns, dm);
    if (h >= 0) hb.x1 = min(x1, (int)(CX + T.nx - h) + 1);
  }
  const HaloScreen &lo = scr[depth ? depth - 1 : 0];
  if (hb.x0 <= hb.x1) {
    if (lo.draw) lo.draw();
    if (clip) halo_clip_rrect(CX + T.ox, CY, HALO_W / 2.0f * T.os, HALO_H / 2.0f * T.os, HALO_CORNER * T.os);
  }
  hb.x0 = x0, hb.x1 = x1;
  halo_item_draw(cover);
  if (depth && scr[depth].draw) scr[depth].draw();
}
