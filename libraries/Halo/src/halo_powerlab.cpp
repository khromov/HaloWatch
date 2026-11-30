// Power lab for Halo: the command power — what the board itself can tell about its power supply, and test states
// to read a USB power meter in. Every state is switched back from the serial port while the USB link stays up;
// only "power nap" takes the port away, and it ends by itself (or on a touch or BOOT).
//
// What the hardware can measure: voltages, not current. The AXP2101's ADC has five channels — battery voltage
// (0x34/35), TS pin (0x36/37), VBUS (0x38/39), VSYS (0x3A/3B), die temperature (0x3C/3D). No current channel and no
// coulomb counter (the AXP192/AXP202 had them; the AXP2101 does not): its fuel gauge (0xA4) gives a percentage only.
// The schematic has no current-sense part either: RP3 (10 mΩ, charger output to VSYS) is not wired to any ADC. So on
// USB — only an external meter; on battery — an estimate from the fuel gauge over hours (capacity × Δ% / Δt).
//
//   power                       report: PMU (voltages, state, rails), CPU clock and load, frame and TE rate, states
//   power cpu 240|160|80|auto   CPU clock pinned (APB stays at 80 MHz: SPI, I2C, I2S and USB are not affected) / back
//                               to the engine's own scaling (240 MHz while drawing, 80 MHz still: halo_frame.cpp)
//   power panel on|off|idle|sleep|deep|cut
//                               on — normal; off — Display Off 0x28 alone (blank, still scanning); idle — Idle Mode
//                               0x39 (8 colours, 15 Hz: what Always On uses); sleep — 0x28 + Sleep In 0x10 (boosters
//                               and oscillator stopped, TE stops: what BOOT's screen off does); deep — + Deep Standby
//                               0x4F; cut — + the module's power enable (EXIO1, DSI_PWR_EN) low. Back from deep and
//                               cut: hardware reset (EXIO0) and the init again, full redraw. With the lab's state
//                               "on", the report shows the state the sketch put the panel in (sleep in, idle mode)
//   power white [B] | black [B] | fill RGB565 [B] | fill off
//                               every pixel one colour (the sketch not drawn), panel brightness B (default 255)
//   power bright N|off          hold the panel brightness at N (0..255) / give it back to the sketch
//   power touch sleep|on        touch chip deep sleep (CST820 0xE5 = 3) / reset and wake (touches do not work asleep)
//   power touch auto|noauto     CST820 low-power scanning after 2 s idle also while awake (0xFE = 0) / only in sleep,
//                               the default (0xFE = 1 awake: halo_touch.cpp)
//   power frames off|on         no frames, no update, no TE interrupts (the frame task wakes once a second)
//   power audio off|on          after music played: held off (I2S, codec, ALDO1) / back to on its own (off after 3 s
//                               of silence, on with the next sound: halo_audio.cpp)
//   power nap N                 real light sleep for N s, on USB too: the port drops off and comes back
//   power pm [off]              ESP-IDF power management (DFS + automatic light sleep): try to switch it on
//   power reg A R [V]           I2C register (hex): read, or write V
//   power reset                 everything back to normal
#include "halo_internal.h"

#include <esp_pm.h>

static HaloI2c pmu, exio, tp;
enum { P_ON, P_OFF, P_IDLE, P_SLEEP, P_DEEP, P_CUT };
static const char *const PANEL[] = {"on", "off (0x28)", "idle mode (0x39)", "sleep in (0x10)", "deep standby (0x4F)",
                                    "power cut (EXIO1 low)"};
static volatile int panel = P_ON, job_to;
static uint32_t slp_in_ms;  // Sleep In sent then: Sleep Out only 120 ms later (CO5300 datasheet)
static bool touch_asleep, touch_auto, adc_on, pm_on;  // touch_auto: the chip's own low-power scan also while awake
static int fill = -1, bright = -1;

static uint8_t pmu_r(uint8_t r) {
  uint8_t v = 0;
  halo_i2c_read(pmu, r, &v, 1);
  return v;
}

static uint16_t pmu_r14(uint8_t r, uint8_t hi_mask) {  // ADC result: high bits in r, low byte in r + 1
  uint8_t b[2] = {};
  halo_i2c_read(pmu, r, b, 2);
  return (uint16_t)((b[0] & hi_mask) << 8 | b[1]);
}

static bool exio_bit(int bit, bool level) {  // TCA9554 output register (0x01): one pin, the rest as they are
  uint8_t v = 0;
  if (!exio || !halo_i2c_read(exio, 0x01, &v, 1)) return false;
  return halo_i2c_write(exio, 0x01, level ? v | 1 << bit : v & ~(1 << bit));
}

// ---------- The panel (jobs: in the frame task, between frames) ----------
static void panel_reset_init() {  // after deep standby or a power cut: reset by the pin, Sleep Out, the registers
  exio_bit(HALO_EXIO_LCD_PWR, 1);
  delay(20);
  exio_bit(HALO_EXIO_LCD_RST, 0);
  delay(20);
  exio_bit(HALO_EXIO_LCD_RST, 1);
  delay(150);
  hd_command(0x11);
  delay(120);
  hd_panel_setup(halo_display_is_on());
  halo_damage_all();  // the panel's memory is gone
}

static void job_panel() {
  switch (panel) {  // first back to normal
    case P_IDLE: hd_command(0x38); break;
    case P_SLEEP: {
      const uint32_t gone = millis() - slp_in_ms;
      if (gone < 120) delay(120 - gone);
      hd_command(0x11);
      delay(10);
      hd_panel_setup(halo_display_is_on());  // Sleep Out reloads the extended registers
      halo_damage_all();
      break;
    }
    case P_DEEP:
    case P_CUT: panel_reset_init(); break;
  }
  panel = P_ON;
  const int to = job_to;
  if (to == P_ON) hd_command(halo_display_is_on() ? 0x29 : 0x28);
  if (to == P_OFF) hd_command(0x28);
  if (to == P_IDLE) hd_command(0x39);
  if (to >= P_SLEEP) hd_command(0x28), hd_command(0x10), delay(6), slp_in_ms = millis();  // 5 ms after Sleep In
  if (to >= P_DEEP) delay(120);  // Sleep In done (boosters off) before the next step
  if (to == P_DEEP) hd_command(0x4F, 0x01);
  if (to == P_CUT) exio_bit(HALO_EXIO_LCD_PWR, 0);
  panel = to;
}

static void panel_set(int to) {
  job_to = to;
  if (!hf_lab_job(job_panel)) LOG("power: the frame task did not run the panel job\n");
}

// ---------- Touch ----------
static void touch_reset() {
  exio_bit(HALO_EXIO_TP_RST, 0);
  delay(20);
  exio_bit(HALO_EXIO_TP_RST, 1);
  delay(150);
}

static void touch_set(bool on) {
  if (!tp) return (void)LOG("power: no touch chip\n");
  const bool v1 = ht_rev() == HALO_REV_V1;
  touch_reset();  // awake either way: in its own low-power scan the chip may not answer I2C
  if (on) {
    ht_touch_setup(touch_auto);  // a report per touch frame, the low-power scan as chosen (halo_touch.cpp)
  } else {
    bool ok = false;
    for (int i = 0; i < 5 && !ok; i++) {
      ok = halo_i2c_write(tp, v1 ? 0xA5 : 0xE5, 0x03);
      if (!ok) delay(10);
    }
    if (!ok) LOG("power: touch chip did not take the sleep command\n");
  }
  touch_asleep = !on;
}

// ---------- The report ----------
static void report() {
  static uint32_t te_prev, tick_prev, drawn_prev, idle_prev[2], t_prev;
  const uint32_t t = (uint32_t)esp_timer_get_time(), te = hd_te_count(), ticks = hf_lab_ticks(), drawn = hf_lab_drawn();
  float load[2] = {-1, -1};
  for (int c = 0; c < 2; c++) {
    const uint32_t idle = ulTaskGetIdleRunTimeCounterForCore(c);
    if (t_prev) load[c] = constrain(100 * (1 - (float)(idle - idle_prev[c]) / (float)(t - t_prev)), 0.0f, 100.0f);
    idle_prev[c] = idle;
  }
  const float sec = t_prev ? (t - t_prev) / 1e6f : 0;
  if (pmu) {
    if (!adc_on) {  // VBUS, VSYS and die temperature channels too (halo_touch.cpp turns on only the battery's)
      uint8_t v;  // a checked read: 0 from a failed one would have switched the battery's channel off
      if (halo_i2c_read(pmu, 0x30, &v, 1) && halo_i2c_write(pmu, 0x30, v | 0x1C)) adc_on = true;
      delay(200);  // the first conversions (20 ms was not enough: 0 V and a die at 385 C)
    }
    const uint8_t s1 = pmu_r(0x00), s2 = pmu_r(0x01), lim = pmu_r(0x16) & 7, dc = pmu_r(0x80), ldo = pmu_r(0x90);
    const bool bat = s1 & 0x08, vbus = (s1 & 0x20) && !(s2 & 0x08);
    static const char *const LIM[] = {"100", "500", "900", "1000", "1500", "2000", "?", "?"};
    static const char *const DIR[] = {"standby", "charging", "discharging", "?"};
    static const char *const CHG[] = {"trickle", "pre-charge", "CC", "CV", "done", "not charging", "?", "?"};
    const float tdie = 22 + (7274 - (int)pmu_r14(0x3C, 0x3F)) / 20.0f;
    LOG("power: VBUS %s %.2f V, VSYS %.2f V, input limit %s mA%s; PMU die %.1f C\n", vbus ? "in" : "none",
        pmu_r14(0x38, 0x3F) / 1000.0f, pmu_r14(0x3A, 0x3F) / 1000.0f, LIM[lim],
        s1 & 0x01 ? " (LIMITING)" : "", tdie);
    if (bat)
      LOG("power: battery %.3f V, %d%%, %s, %s\n", pmu_r14(0x34, 0x1F) / 1000.0f, min(100, (int)pmu_r(0xA4)),
          DIR[(s2 >> 5) & 3], CHG[s2 & 7]);
    else
      LOG("power: no battery\n");
    LOG("power: rails — DCDC on 0x%02x (DCDC1 %.1f V = VCC3V3), PWM 0x%02x; LDO on 0x%02x 0x%02x (ALDO1 %s %.1f V = "
        "codec analog and mic)\n", dc, (1500 + 100 * (pmu_r(0x82) & 0x1F)) / 1000.0f, pmu_r(0x81), ldo, pmu_r(0x91),
        ldo & 1 ? "on" : "off", (500 + 100 * (pmu_r(0x92) & 0x1F)) / 1000.0f);
  } else {
    LOG("power: AXP2101 not found\n");
  }
  if (sec > 0)
    LOG("power: cpu %lu MHz, load core0 %.0f%% core1 %.0f%%, chip %.1f C; TE %.0f/s, frame task %.0f/s, drawn %.1f/s "
        "(over %.1f s)\n", (unsigned long)getCpuFrequencyMhz(), load[0], load[1], temperatureRead(), (te - te_prev) / sec,
        (ticks - tick_prev) / sec, (drawn - drawn_prev) / sec, sec);
  else
    LOG("power: cpu %lu MHz, chip %.1f C (rates and load: from the next power)\n", (unsigned long)getCpuFrequencyMhz(),
        temperatureRead());
  te_prev = te, tick_prev = ticks, drawn_prev = drawn, t_prev = t;
  const int au = ha_lab_audio(-1);
  const char *ts = "asleep";
  uint8_t fe = 0;
  if (!touch_asleep) ts = !tp || ht_rev() != HALO_REV_V2 ? "on"
                          : !halo_i2c_read(tp, 0xFE, &fe, 1) ? "on (no I2C answer: in its low-power scan)"
                          : fe ? "on, full scan (auto low-power off)" : "on, auto low-power after idle";
  // The lab's own state, or — when that is "on" — what the sketch did: screen off is Sleep In, Always On Idle Mode
  const int pm = hd_mode(), shown = panel != P_ON ? panel : pm & 1 ? P_SLEEP : pm & 2 ? P_IDLE : P_ON;
  LOG("power: panel %s, brightness %s%d (sketch %d), screen %s; touch %s; frames %s; audio %s%s\n", PANEL[shown],
      bright >= 0 ? "held " : "", bright >= 0 ? bright : hf_lab_sketch_bright(), hf_lab_sketch_bright(),
      halo_display_is_on() ? "on" : "off", ts, hf_lab_frames_on() ? "on" : "OFF",
      au < 0 ? "never started" : au ? "running (I2S + codec)" : "off (I2S, codec, ALDO1)", fill >= 0 ? "; fill on" : "");
}

static void help() {
  LOG("power — report | cpu 240|160|80|auto | panel on|off|idle|sleep|deep|cut | white [B] | black [B] | fill RGB565 [B]\n");
  LOG("power — fill off | bright N|off | touch sleep|on|auto|noauto | frames off|on | audio off|on | nap N | pm [off]\n");
  LOG("power — reg A R [V] (I2C, hex) | reset (everything back)\n");
}

static void set_fill(int c, int b) {
  fill = c, bright = c >= 0 ? b : -1;
  hf_lab_fill(fill), hf_lab_bright(bright);
}

static void cmd_power(const char *a) {
  char w1[12] = "", w2[12] = "", w3[12] = "";
  sscanf(a, "%11s %11s %11s", w1, w2, w3);
  if (!pmu) pmu = ht_dev(1), exio = ht_dev(2), tp = ht_dev(0);
  if (!*w1) return report();
  if (!strcmp(w1, "cpu")) {
    if (!strcmp(w2, "auto")) {
      halo_cpu_scaling(true);
      return (void)LOG("power: cpu scaling on (240 MHz drawing, 80 MHz still)\n");
    }
    const int f = atoi(w2);
    if (f != 80 && f != 160 && f != 240) return help();
    halo_cpu_scaling(false);
    setCpuFrequencyMhz(f);
    return (void)LOG("power: cpu pinned at %lu MHz (power cpu auto — scaling again)\n", (unsigned long)getCpuFrequencyMhz());
  }
  if (!strcmp(w1, "panel")) {
    static const char *const N[] = {"on", "off", "idle", "sleep", "deep", "cut"};
    for (int i = 0; i < 6; i++)
      if (!strcmp(w2, N[i])) {
        panel_set(i);
        return (void)LOG("power: panel %s\n", PANEL[panel]);
      }
    return help();
  }
  if (!strcmp(w1, "white") || !strcmp(w1, "black")) {
    set_fill(*w1 == 'w' ? 0xFFFF : 0, *w2 ? constrain(atoi(w2), 0, 255) : 255);
    return (void)LOG("power: every pixel %s, brightness %d\n", w1, bright);
  }
  if (!strcmp(w1, "fill")) {
    if (!strcmp(w2, "off") || !*w2) set_fill(-1, -1);
    else set_fill((int)(strtol(w2, nullptr, 16) & 0xFFFF), *w3 ? constrain(atoi(w3), 0, 255) : 255);
    return (void)(fill >= 0 ? LOG("power: every pixel 0x%04x, brightness %d\n", fill, bright)
                            : LOG("power: the sketch draws again\n"));
  }
  if (!strcmp(w1, "bright")) {
    bright = strcmp(w2, "off") && *w2 ? constrain(atoi(w2), 0, 255) : -1;
    hf_lab_bright(bright);
    return (void)LOG("power: brightness %s %d\n", bright >= 0 ? "held at" : "back to the sketch's",
                     bright >= 0 ? bright : hf_lab_sketch_bright());
  }
  if (!strcmp(w1, "touch")) {
    if (!strcmp(w2, "auto") || !strcmp(w2, "noauto")) {  // CST820 0xFE: 1 — never its own low-power scan (as found)
      if (!tp || ht_rev() != HALO_REV_V2) return (void)LOG("power: CST820 only\n");
      // In its low-power scan the chip does not answer I2C: back to full scan by a reset (0xFE comes back as 1)
      touch_auto = !strcmp(w2, "auto");
      const bool aut = touch_auto;
      touch_set(true);
      return (void)LOG("power: touch chip auto low-power %s\n", aut ? "ON (after 2 s idle)" : "off (always full scan)");
    }
    if (strcmp(w2, "sleep") && strcmp(w2, "on")) return help();
    touch_set(!strcmp(w2, "on"));
    return (void)LOG("power: touch %s\n", touch_asleep ? "asleep (touches do nothing)" : "on");
  }
  if (!strcmp(w1, "frames")) {
    hf_lab_frames(strcmp(w2, "off") != 0);
    return (void)LOG("power: frames %s\n", hf_lab_frames_on() ? "on" : "OFF (no update, no TE wake-ups)");
  }
  if (!strcmp(w1, "audio")) {
    const int r = ha_lab_audio(strcmp(w2, "off") ? 1 : 0);
    return (void)LOG("power: audio %s\n", r < 0 ? "never started (nothing to stop)" : r ? "running" : "stopped");
  }
  if (!strcmp(w1, "nap")) {
    const int s = constrain(atoi(w2), 1, 600);
    LOG("power: real light sleep for %d s — the port drops off and comes back; touch or BOOT ends it earlier\n", s);
    return hp_nap(s * 1000u);
  }
  if (!strcmp(w1, "pm")) {
    const bool on = strcmp(w2, "off") != 0;
    esp_pm_config_t c = {};
    c.max_freq_mhz = 240, c.min_freq_mhz = on ? 80 : 240, c.light_sleep_enable = on;
    const esp_err_t e = esp_pm_configure(&c);
    if (e == ESP_OK) pm_on = on;
    LOG("power: esp_pm_configure (DFS 80..240 MHz, auto light sleep %s): %s\n", on ? "on" : "off", esp_err_to_name(e));
    if (e == ESP_ERR_NOT_SUPPORTED)
      LOG("power: CONFIG_PM_ENABLE is off in this Arduino core: no DFS, no automatic light sleep (see cpu, nap)\n");
    return;
  }
  if (!strcmp(w1, "reg")) {
    const uint8_t addr = strtol(w2, nullptr, 16), reg = strtol(w3, nullptr, 16);
    const char *val = a;
    for (int k = 0; k < 3 && val; k++) val = strchr(val + 1, ' ');  // the 4th word, if any
    HaloI2c d = addr == 0x34 && pmu ? pmu : addr == 0x20 && exio ? exio : addr == 0x15 && tp ? tp : halo_i2c(addr);
    if (!d) return (void)LOG("power: nothing at 0x%02x\n", addr);
    if (val && *++val) halo_i2c_write(d, reg, (uint8_t)strtol(val, nullptr, 16));
    uint8_t v = 0;
    const bool ok = halo_i2c_read(d, reg, &v, 1);
    return (void)LOG("power: 0x%02x reg 0x%02x = %s0x%02x\n", addr, reg, ok ? "" : "(no answer) ", v);
  }
  if (!strcmp(w1, "reset")) {
    halo_cpu_scaling(true);
    if (pm_on) cmd_power("pm off");
    if (!hf_lab_frames_on()) hf_lab_frames(true);
    if (panel != P_ON) panel_set(P_ON);
    if (fill >= 0 || bright >= 0) set_fill(-1, -1);
    if (touch_asleep || touch_auto) touch_auto = false, touch_set(true);
    if (ha_lab_audio(-1) == 0) ha_lab_audio(1);
    return (void)LOG("power: everything back to normal\n");
  }
  help();
}

void hl_begin() {
  halo_command("power", cmd_power);
}
