// Внутреннее устройство Halo: то, чем файлы библиотеки пользуются друг у друга. Скетчу не нужно.
#pragma once

#include "Halo.h"

// Пины платы (Waveshare ESP32-S3-Touch-AMOLED-1.8: схема, BSP и примеры Waveshare; у V1 и V2 выводы одни и те же)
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
// Звук: I2S к кодеку ES8311 (динамик) и усилитель динамика (NS4150B)
#define HALO_PIN_MCLK 16
#define HALO_PIN_BCLK 9
#define HALO_PIN_LRCK 45
#define HALO_PIN_DOUT 8
#define HALO_PIN_PA 46
// Расширитель выводов TCA9554 (I2C 0x20): сбросы и питание панели — через него. Его INT к ESP32 не подведён — входы
// (датчик движения, часы, кнопка PWR) только опросом по I2C
#define HALO_EXIO_LCD_RST 0
#define HALO_EXIO_LCD_PWR 1
#define HALO_EXIO_TP_RST 2
#define HALO_EXIO_RTC_INT 3
#define HALO_EXIO_PWR_KEY 4  // через инвертор: 1 — нажата
#define HALO_EXIO_AXP_IRQ 5
#define HALO_EXIO_IMU_INT1 6  // QMI8658 INT1
#define HALO_EXIO_SD_CS 7

// ---------- Плата (halo_touch.cpp): шина I2C, расширитель, какая ревизия ----------
// Две ревизии: V1 — дисплей SH8601 и тач FT3168 (0x38), V2 — дисплей CO5300 (столбцы со сдвигом 16) и тач CST820
// (0x15). Различаем по тачу: после его сброса отвечает один из адресов
enum : uint8_t { HALO_REV_UNKNOWN, HALO_REV_V1, HALO_REV_V2 };
bool ht_bus_begin();  // шина, расширитель: питание панели, сбросы панели и тача; ревизия — по тачу
uint8_t ht_rev();
int ht_exio();        // входы расширителя (байт), −1 — не ответил

// ---------- Дисплей (halo_display.cpp) ----------
bool hd_begin(uint32_t hz, int buffers, uint8_t brightness, int x_offset);  // x_offset — сдвиг столбцов панели
uint16_t *hd_buffer();                       // свободный DMA-буфер (ждёт, если все в очереди)
void hd_send(int x0, int y, int w, int rows);  // буфер, выданный hd_buffer, — в очередь (не ждёт)
void hd_wait_idle();                         // всё ушло на дисплей
bool hd_wait_te(uint32_t count, uint32_t timeout_ms);  // ждать, пока счётчик TE дойдёт до count (дошёл — сразу)
void hd_te_snapshot(uint32_t *count, uint32_t *rise);   // номер последнего TE и его время — согласованной парой
uint32_t hd_te_count();
uint32_t hd_te_period();
uint32_t hd_te_rise();
uint32_t hd_te_blank();                    // пауза TE: с её концом начинается проход по строкам
void hd_set_brightness(uint8_t level);       // между кадрами (зовёт движок)
void hd_set_power(bool on);                  // панель видна / погашена — тоже между кадрами
int hd_buffers();
void hd_state(int *fly, int *queued, int *free_bufs);  // очередь вывода — для sys (кто чего ждёт)
void hd_regs(char *out, int n);  // регистры канала DMA и SPI2 — для sys (разбор зависаний)

// Шина I2C тача (halo_touch.cpp): ещё одно устройство на ней (400 кГц), nullptr — не ответило или шины нет
struct i2c_master_dev_t;
i2c_master_dev_t *ht_i2c_device(uint8_t addr);
// Шина занята: задача тача держит её на время своих обменов, сон — на время сна (не уснуть посреди обмена)
void ht_bus_lock();
void ht_bus_unlock();
void ht_kick();  // прочитать отчёт тача сейчас (его прерывание могло быть выключено — сон)

// ---------- Сон (halo_power.cpp) ----------
void hp_frame_end();  // движок, когда кадр уже на экране: уснуть, если просили; «притворяясь» — ждать пробуждения
void hp_motion_poll(int exio);  // задача тача, раз в 100 мс: входы расширителя — сменился INT1 датчика движения?
void hu_swallow_touch();  // касание, которое разбудило: не нажатие, пока палец не отпустят (halo_ui.cpp)
void hf_swallow_boot();   // нажатие BOOT, которое разбудило: не нажатие (halo_frame.cpp)

// ---------- Тач (halo_touch.cpp) ----------
bool ht_begin();

// ---------- Интерфейс (halo_ui.cpp) ----------
void hu_begin();  // пружины по умолчанию, команды искусственного пальца
// Момент, в котором брать настоящий палец для готовящегося кадра (мкс, часы платы): движок ставит его перед update —
// на одном и том же расстоянии до показа кадра, чтобы шаг под пальцем был ровным (halo_frame.cpp)
extern uint32_t hf_finger_t;

// Профайлер по видам элементов (halo_ui.cpp пишет, halo_frame.cpp печатает по команде prof)
#define HP_PARTS 10  // 0..7 — виды HaloItem, 8 — чёрный фон пачки, 9 — остальное в draw
#define HP_CLEAR 8
extern volatile bool hp_on;
extern uint32_t hp_cyc[2][HP_PARTS];

// ---------- Ядро (halo_core.cpp) ----------
void hc_begin(const char *name);
void hc_trace_setup();
void hc_loop();
void hc_send_image(const uint16_t *px, int w, int h);  // для shot: SHOT w h / пиксели / SHOT END сумма
void hc_stage(int s);   // шаг запуска (0 core, 1 display bus, 2 panel, 3 dma, 4 touch, 5 tasks, 6 first frame, 7 running)
bool hc_safe_mode();    // упали два раза подряд — запуск без экрана
void hc_boot_done();    // запуск кончился: снять сторожевой таймер с setup()
