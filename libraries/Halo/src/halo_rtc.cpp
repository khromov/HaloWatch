// Часы реального времени PCF85063A (I2C 0x51) на AMOLED-1.8. Питание — от резервного выхода чипа питания: время
// идёт, пока подключена батарея или USB, даже когда плата выключена. Хранят «настенное» время без пояса (Halo и
// HaloWatch считают его UTC).
// Регистры: 0x04 секунды (бит 7 — OS: генератор останавливался, время не верно), 0x05 минуты, 0x06 часы (24 ч),
// 0x07 число, 0x08 день недели, 0x09 месяц, 0x0A год 0..99 — всё в BCD. Запись 0x04 со сброшенным OS — время верно.
#include "halo_internal.h"

#include <driver/i2c_master.h>
#include <time.h>

static HaloI2c rtc;
static bool tried;

static HaloI2c dev() {
  if (!tried) tried = true, rtc = ht_bus_begin() ? halo_i2c(0x51) : nullptr;
  return rtc;
}

static int bcd(uint8_t v) {
  return (v >> 4) * 10 + (v & 15);
}
static uint8_t to_bcd(int v) {
  return (uint8_t)((v / 10) << 4 | v % 10);
}

bool halo_rtc_read(time_t *out) {
  uint8_t b[7];
  if (!dev() || !halo_i2c_read(rtc, 0x04, b, 7) || (b[0] & 0x80)) return false;
  struct tm t = {};
  t.tm_sec = bcd(b[0] & 0x7F), t.tm_min = bcd(b[1] & 0x7F), t.tm_hour = bcd(b[2] & 0x3F);
  t.tm_mday = bcd(b[3] & 0x3F), t.tm_mon = bcd(b[5] & 0x1F) - 1, t.tm_year = bcd(b[6]) + 100;
  if (t.tm_mon < 0 || t.tm_mon > 11 || !t.tm_mday) return false;
  // Как UTC, без пояса: mktime по TZ — поэтому сначала дни с 1970 руками
  const int y = t.tm_year + 1900, m = t.tm_mon + 1;
  const int a = (14 - m) / 12, yy = y + 4800 - a, mm = m + 12 * a - 3;
  const long jdn = t.tm_mday + (153 * mm + 2) / 5 + 365L * yy + yy / 4 - yy / 100 + yy / 400 - 32045;
  *out = (time_t)(jdn - 2440588) * 86400 + t.tm_hour * 3600 + t.tm_min * 60 + t.tm_sec;
  return true;
}

bool halo_rtc_write(time_t v) {
  if (!dev()) return false;
  struct tm t;
  gmtime_r(&v, &t);
  // Одной записью с 0x04: чип не успеет перейти через секунду посреди
  const uint8_t b[8] = {0x04, to_bcd(t.tm_sec), to_bcd(t.tm_min), to_bcd(t.tm_hour), to_bcd(t.tm_mday),
                        (uint8_t)t.tm_wday, to_bcd(t.tm_mon + 1), to_bcd(t.tm_year % 100)};
  ht_bus_lock();
  const bool ok = i2c_master_transmit(rtc, b, sizeof(b), 20) == ESP_OK;
  ht_bus_unlock();
  return ok;
}
