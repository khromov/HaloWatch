// Sound for Halo: a speaker through the ES8311 codec (I2C 0x18 — on the touch bus) and an amplifier (GPIO46).
//
// I2S (ESP-IDF i2s_std driver): the ESP32 drives the bus — MCLK = 256·fs on GPIO16, BCLK 9, LRCK 45, data 8; 16 bit,
// stereo (the same in both channels: there is one speaker). The codec is the slave, clocked from MCLK. The ES8311
// registers come from the Espressif driver (es8311.c, Apache-2.0; also in lib/AmoledAudio): reset, clocking for
// MCLK = 256·fs (the same for 16,000…48,000 Hz), 16-bit format, DAC and output power, volume — register 0x32.
//
// The sketch supplies the sound: the audio task (core 0) calls fill(buf, n) — n mono samples; returning fewer than n
// means silence from there on. Once silence lasts longer than 150 ms the amplifier is off (the speaker doesn't hiss)
// and the DMA sends zeros on its own. The DMA buffer is 6 × 256 frames (~70 ms at 22,050 Hz): a write to flash
// (settings) briefly stops the tasks running from flash, and the sound plays on from the buffer meanwhile.
//
// Power: after SUSPEND_MS of silence everything is switched off — the codec to standby, the I2S channel (clocks and
// DMA) stopped, and the codec's analog supply (AXP2101 ALDO1 → A3V3: codec AVDD and the mic; its digital side is on
// VCC3V3, so it stays on the I2C bus). The task then looks for sound 10 times a second, or at once on halo_audio_kick.
// Sound again: ALDO1 on, I2S on, the codec set up from reset, ~60 ms of zeros, and only then the amplifier — the DAC
// powering up is not heard as a pop. ALDO1 is off from the start until the first sound (halo_touch.cpp), and the first
// sound comes up the same way: halo_audio_begin only prepares the I2S channel. Before a real sleep everything is
// switched off at once (ha_sleep): the countdown does not run while the board sleeps.
#include "halo_internal.h"

#include <driver/gpio.h>
#include <driver/i2c_master.h>
#include <driver/i2s_std.h>

#define FRAMES 256
static i2s_chan_handle_t tx;
static i2c_master_dev_handle_t es;
static HaloAudioFill fill_cb;
static int rate;
static volatile int volume = 60;
static volatile bool vol_dirty;

static void es_w(uint8_t r, uint8_t v) {
  const uint8_t b[2] = {r, v};
  i2c_master_transmit(es, b, 2, 20);
}

static uint8_t es_r(uint8_t r) {
  uint8_t v = 0;
  i2c_master_transmit_receive(es, &r, 1, &v, 1, 20);
  return v;
}

static uint8_t vol_reg(int v) {  // 0..100 → register 0x32 (as es8311_voice_volume_set: 0 — silence, 100 — +32 dB)
  return v <= 0 ? 0 : (uint8_t)(v * 256 / 100 - 1);
}

// ES8311: clocks, 16-bit format, DAC and output powered (the I2S channel must be running: the codec needs MCLK)
static void es_setup() {
  // reset and power-on, MCLK from the pin, all clocks on; dividers for MCLK = 256·fs (pre_div 1, ×1, adc/dac div 1,
  // single speed, LRCK = MCLK/256, BCLK = MCLK/4, OSR 0x10)
  es_w(0x00, 0x1F), es_w(0x00, 0x00), es_w(0x00, 0x80);
  es_w(0x01, 0x3F);
  es_w(0x06, es_r(0x06) & ~0x20);                // BCLK not inverted
  es_w(0x02, es_r(0x02) & 0x07);                 // pre_div 1, pre_multi ×1
  es_w(0x03, 0x10), es_w(0x04, 0x10), es_w(0x05, 0x00);
  es_w(0x06, (es_r(0x06) & 0xE0) | 0x03);        // BCLK = MCLK / 4
  es_w(0x07, es_r(0x07) & 0xC0), es_w(0x08, 0xFF);  // LRCK = MCLK / 256
  es_w(0x00, es_r(0x00) & 0xBF);                 // slave
  es_w(0x09, 0x0C), es_w(0x0A, 0x0C);            // 16 bit in and out
  es_w(0x0D, 0x01), es_w(0x0E, 0x02), es_w(0x12, 0x00), es_w(0x13, 0x10);  // power: analog, DAC, output
  es_w(0x1C, 0x6A), es_w(0x37, 0x08);            // no equalizers
  es_w(0x32, vol_reg(volume));
}

// ES8311 down to standby (as es8311_suspend in Espressif's driver): DAC muted, analog, DAC and ADC powered down
static void es_suspend() {
  es_w(0x32, 0x00), es_w(0x17, 0x00), es_w(0x0E, 0xFF), es_w(0x12, 0x02), es_w(0x14, 0x00);
  es_w(0x0D, 0xFA), es_w(0x15, 0x00), es_w(0x37, 0x08), es_w(0x45, 0x01);
}

#define SUSPEND_MS 3000  // this long silent — the codec, I2S and ALDO1 off
#define WARMUP_MS 60     // after the codec comes back: zeros before the amplifier goes on

static TaskHandle_t task;
static volatile bool lab_off;   // power lab: held off (power audio off)
static volatile bool running;   // I2S and the codec on (false — suspended, or not started yet)
static volatile bool powered;   // anything on: ALDO1, I2S, the codec — also while resume() is bringing them up
static volatile bool sleep_req; // the board is about to sleep for real: off now (ha_sleep); the task clears it
static volatile uint32_t suspends;

static void suspend() {  // the amplifier is already off
  ht_bus_lock();
  es_suspend();
  ht_bus_unlock();
  i2s_channel_disable(tx);
  ht_pmu_aldo1(false);
  running = false, powered = false, suspends++;
}

static void resume() {
  powered = true;
  ht_pmu_aldo1(true);
  delay(5);  // the LDO up
  i2s_channel_enable(tx);  // MCLK first: the codec takes its settings with the clock running
  ht_bus_lock();
  es_setup();
  ht_bus_unlock();
  vol_dirty = false, running = true;
}

void halo_audio_kick() {
  if (task) xTaskNotifyGive(task);
}

static void audio_task(void *) {
  static int16_t mono[FRAMES], st[FRAMES * 2];
  bool pa = false;
  int silent = 0;  // silent samples in a row
  for (;;) {
    if (lab_off || !running) {  // off: look for sound 10 times a second (or at once on halo_audio_kick)
      if (pa) gpio_set_level((gpio_num_t)HALO_PIN_PA, 0), pa = false;
      if (sleep_req && !powered) sleep_req = false;  // already off: nothing to do for the sleep
      if (lab_off) {
        if (running) suspend();
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
        continue;
      }
      const int n = fill_cb ? fill_cb(mono, FRAMES) : 0;
      if (n <= 0) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
        continue;
      }
      resume();
      memset(st, 0, sizeof(st));
      size_t w = 0;
      for (int i = 0; i < WARMUP_MS * rate / 1000 / FRAMES + 1; i++)
        i2s_channel_write(tx, st, sizeof(st), &w, pdMS_TO_TICKS(200));
      if (sleep_req) {  // a real sleep was asked for while it came up: off again, the amplifier never on
        suspend(), sleep_req = false;
        continue;
      }
      gpio_set_level((gpio_num_t)HALO_PIN_PA, 1), pa = true, silent = 0;
      for (int i = 0; i < FRAMES; i++) st[2 * i] = st[2 * i + 1] = i < n ? mono[i] : 0;
      i2s_channel_write(tx, st, sizeof(st), &w, pdMS_TO_TICKS(200));
      continue;
    }
    if (sleep_req) {  // a real sleep is coming: the amplifier, a moment for it to go quiet, then everything
      if (pa) gpio_set_level((gpio_num_t)HALO_PIN_PA, 0), pa = false, vTaskDelay(pdMS_TO_TICKS(20));
      suspend(), sleep_req = false;
      continue;
    }
    if (vol_dirty) {
      vol_dirty = false;
      ht_bus_lock();
      es_w(0x32, vol_reg(volume));
      ht_bus_unlock();
    }
    const int n = fill_cb ? fill_cb(mono, FRAMES) : 0;
    if (n <= 0) {
      silent += FRAMES;
      if (pa && silent > rate * 15 / 100) gpio_set_level((gpio_num_t)HALO_PIN_PA, 0), pa = false;
      if (!pa) {  // quiet: the DMA sends zeros on its own (auto_clear); long enough — everything off
        if (silent > rate / 1000 * SUSPEND_MS) suspend();
        else ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10)), silent += rate / 100 - FRAMES;  // ~10 ms of silence
        continue;
      }
    } else {
      silent = 0;
      if (!pa) gpio_set_level((gpio_num_t)HALO_PIN_PA, 1), pa = true;
    }
    for (int i = 0; i < FRAMES; i++) st[2 * i] = st[2 * i + 1] = i < n ? mono[i] : 0;
    size_t w = 0;
    i2s_channel_write(tx, st, sizeof(st), &w, pdMS_TO_TICKS(200));
  }
}

bool halo_audio_begin(HaloAudioFill fill, int sample_rate) {
  if (tx) return true;
  es = ht_i2c_device(0x18);
  if (!es) {
    LOG("audio: ES8311 NOT FOUND\n");
    return false;
  }
  rate = sample_rate, fill_cb = fill;
  gpio_set_direction((gpio_num_t)HALO_PIN_PA, GPIO_MODE_OUTPUT);
  gpio_set_level((gpio_num_t)HALO_PIN_PA, 0);
  // Only the I2S channel is prepared here, stopped. The codec's supply, the clocks and the codec come on in the task
  // with the first sound, the way they do after a pause (resume: zeros first, then the amplifier). They used to be
  // powered here, and the task then switched the amplifier on with the very first samples — the one start without
  // the 60 ms that keep the DAC's power-up from being heard
  i2s_chan_config_t cc = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
  cc.dma_desc_num = 6, cc.dma_frame_num = FRAMES, cc.auto_clear = true;
  if (i2s_new_channel(&cc, &tx, nullptr) != ESP_OK) return LOG("audio: I2S FAILED\n"), tx = nullptr, false;
  i2s_std_config_t sc = {};
  sc.clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG((uint32_t)rate);
  sc.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;
  sc.slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO);
  sc.gpio_cfg.mclk = (gpio_num_t)HALO_PIN_MCLK, sc.gpio_cfg.bclk = (gpio_num_t)HALO_PIN_BCLK;
  sc.gpio_cfg.ws = (gpio_num_t)HALO_PIN_LRCK, sc.gpio_cfg.dout = (gpio_num_t)HALO_PIN_DOUT;
  sc.gpio_cfg.din = I2S_GPIO_UNUSED;
  if (i2s_channel_init_std_mode(tx, &sc) != ESP_OK) {
    i2s_del_channel(tx), tx = nullptr;
    return LOG("audio: I2S FAILED\n"), false;
  }
  xTaskCreatePinnedToCore(audio_task, "halo_audio", 3072, nullptr, 5, &task, 0);
  LOG("audio: ES8311 ok, %d Hz\n", rate);
  return true;
}

void halo_audio_volume(int v) {
  volume = constrain(v, 0, 100), vol_dirty = true;
}

int halo_audio_get_volume() {
  return volume;
}

// Power lab: on < 0 — only ask. Returns: −1 — audio never started, 0 — off (held by the lab, or suspended after
// silence), 1 — running
int ha_lab_audio(int on) {
  if (!tx) return -1;
  if (on == 0 && !lab_off) lab_off = true, halo_audio_kick(), delay(50);  // the task suspends it
  else if (on > 0 && lab_off) lab_off = false, halo_audio_kick();
  return running ? 1 : 0;
}

uint32_t ha_suspends() {
  return suspends;
}

// halo_power.cpp, before a real sleep: everything off now. The SUSPEND_MS countdown runs only while the board is awake:
// paused and put to sleep (BOOT) within those 3 s, the codec, I2S and ALDO1 stayed on through the whole sleep. (While
// sound plays this is not reached: the sketch holds the board awake.) Waits for the task to do it, 400 ms at most. It
// looks at "powered", not "running": while resume() is bringing the sound up "running" is still false, and a sleep
// asked for then used to find nothing to switch off. The request stays until the task has acted on it (it used to be
// withdrawn after 100 ms, which the warm-up, the first write and the amplifier's 20 ms could outlast)
void ha_sleep() {
  if (!task || !powered) return;
  sleep_req = true;
  halo_audio_kick();
  for (int i = 0; i < 200 && powered; i++) delay(2);
  if (powered) LOG("audio: still on as the board goes to sleep\n");
}
