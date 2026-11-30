// Halo internals: what the library's files use from each other. A sketch does not need it.
#pragma once

#include "Halo.h"

// Board pins (Waveshare ESP32-S3-Touch-AMOLED-1.8: Waveshare's schematic, BSP and examples; same pins on V1 and V2)
#define HALO_PIN_SD0 4
#define HALO_PIN_SD1 5
#define HALO_PIN_SD2 6
#define HALO_PIN_SD3 7
#define HALO_PIN_SCLK 11
#define HALO_PIN_CS 12
#define HALO_PIN_TE 13
#define HALO_PIN_SDA 15
#define HALO_PIN_SCL 14
#define HALO_PIN_TP_INT 21
#define HALO_PIN_BOOT 0
// Sound: I2S to the ES8311 codec (speaker) and the speaker amplifier (NS4150B)
#define HALO_PIN_MCLK 16
#define HALO_PIN_BCLK 9
#define HALO_PIN_LRCK 45
#define HALO_PIN_DOUT 8
#define HALO_PIN_PA 46
// TCA9554 IO expander (I2C 0x20): the resets and the panel's power go through it. Its INT reaches no ESP32 pin — the
// inputs (motion sensor, clock, PWR button) are only polled over I2C
#define HALO_EXIO_LCD_RST 0
#define HALO_EXIO_LCD_PWR 1
#define HALO_EXIO_TP_RST 2
#define HALO_EXIO_RTC_INT 3
#define HALO_EXIO_PWR_KEY 4  // through an inverter: 1 — pressed
#define HALO_EXIO_AXP_IRQ 5
#define HALO_EXIO_IMU_INT1 6  // QMI8658 INT1
#define HALO_EXIO_SD_CS 7

// ---------- Board (halo_touch.cpp): I2C bus, expander, which revision ----------
// Two revisions: V1 — SH8601 display and FT3168 touch (0x38), V2 — CO5300 display (columns offset by 16) and CST820
// touch (0x15). Told apart by the touch: after its reset one of the two addresses answers
enum : uint8_t { HALO_REV_UNKNOWN, HALO_REV_V1, HALO_REV_V2 };
bool ht_bus_begin();  // bus, expander: panel power, panel and touch resets; the revision — from the touch
uint8_t ht_rev();
int ht_exio();        // the expander's inputs (a byte), −1 — did not answer

// ---------- Display (halo_display.cpp) ----------
bool hd_begin(uint32_t hz, int buffers, uint8_t brightness, int x_offset);  // x_offset — the panel's column offset
uint16_t *hd_buffer();                       // a free DMA buffer (waits if all of them are queued)
void hd_send(int x0, int y, int w, int rows);  // the buffer given by hd_buffer — into the queue (doesn't wait)
void hd_wait_idle();                         // everything has gone to the display
bool hd_wait_te(uint32_t count, uint32_t timeout_ms);  // wait for the TE counter to reach count (if reached — at once)
void hd_te_snapshot(uint32_t *count, uint32_t *rise);   // the last TE's number and its time — as a consistent pair
uint32_t hd_te_count();
uint32_t hd_te_period();
uint32_t hd_te_rise();
uint32_t hd_te_blank();                    // the TE pause: the row scan starts when it ends
void hd_set_brightness(uint8_t level);       // between frames (called by the engine)
void hd_set_power(bool on);                  // panel visible / off — also between frames
int hd_buffers();
void hd_state(int *fly, int *queued, int *free_bufs);  // the output queue — for sys (who is waiting for what)
void hd_regs(char *out, int n);  // DMA channel and SPI2 registers — for sys (debugging hangs)

// The touch I2C bus (halo_touch.cpp): one more device on it (400 kHz), nullptr — did not answer or there is no bus
struct i2c_master_dev_t;
i2c_master_dev_t *ht_i2c_device(uint8_t addr);
// The bus is busy: the touch task holds it for its transfers, the sleep — for the sleep (so as not to fall asleep
// mid-transfer)
void ht_bus_lock();
void ht_bus_unlock();
void ht_kick();  // read a touch report now (its interrupt may have been off — sleep)

// ---------- Sleep (halo_power.cpp) ----------
void hp_frame_end();  // the engine, once the frame is on screen: sleep if asked; when "pretending" — wait for a wake-up
void hp_motion_poll(int exio);  // the touch task, every 100 ms: the expander's inputs — has the motion INT1 flipped?
void hu_swallow_touch();  // the touch that woke the board: not a press until the finger is lifted (halo_ui.cpp)
void hf_swallow_boot();   // the BOOT press that woke the board: not a press (halo_frame.cpp)

// ---------- Touch (halo_touch.cpp) ----------
bool ht_begin();

// ---------- UI (halo_ui.cpp) ----------
void hu_begin();  // default springs, synthetic finger commands
// The moment at which to take the real finger for the frame being prepared (µs, board clock): the engine sets it
// before update — at the same distance before the frame is shown, so the step under the finger is even (halo_frame.cpp)
extern uint32_t hf_finger_t;

// Profiler by item kind (halo_ui.cpp records, halo_frame.cpp prints on the prof command)
#define HP_PARTS 10  // 0..7 — HaloItem kinds, 8 — the band's black background, 9 — the rest of draw
#define HP_CLEAR 8
extern volatile bool hp_on;
extern uint32_t hp_cyc[2][HP_PARTS];

// ---------- Core (halo_core.cpp) ----------
void hc_begin(const char *name);
void hc_trace_setup();
void hc_loop();
void hc_send_image(const uint16_t *px, int w, int h);  // for shot: SHOT w h / pixels / SHOT END checksum
void hc_stage(int s);   // boot step (0 core, 1 display bus, 2 panel, 3 dma, 4 touch, 5 tasks, 6 first frame, 7 running)
bool hc_safe_mode();    // crashed twice in a row — start without the screen
void hc_boot_done();    // startup is over: take the watchdog off setup()
