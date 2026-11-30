// Real-time clock PCF85063A (I2C 0x51) on the AMOLED-1.8. Powered from the backup output of the power chip: time
// runs while a battery or USB is connected, even when the board is off. It keeps "wall" time with no time zone (Halo
// and HaloWatch take it as UTC).
// Registers: 0x04 seconds (bit 7 — OS: the oscillator has stopped, the time is not valid), 0x05 minutes, 0x06 hours
// (24 h), 0x07 day, 0x08 weekday, 0x09 month, 0x0A year 0..99 — all in BCD. Writing 0x04 with OS cleared — time valid.
// 0x00 — Control_1: bit 5 — STOP (the clock stands still), bit 1 — 12-hour mode (hours 1..12, bit 5 of the hours — PM),
// bit 0 — CAP_SEL. The chip keeps all of it on the backup rail, through whatever firmware ran before this one: a write
// of the time puts the clock in 24-hour mode and running, and a read copes with either.
// CAP_SEL is the chip's own load capacitance for the crystal: 0 — 7 pF (the reset value, and what our board has),
// 1 — 12.5 pF. The schematic adds 22 pF from each crystal pin to ground (C22, C23) on top of it. Which setting keeps
// better time on this board is not known without measuring the drift over days — it is left as it is found.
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
  uint8_t r[11];  // from Control_1 (0x00) to the year (0x0A) in one read
  if (!dev() || !halo_i2c_read(rtc, 0x00, r, sizeof(r))) return false;
  const uint8_t c = r[0], *b = r + 4;
  if ((b[0] & 0x80) || (c & 0x20)) return false;  // the oscillator has stopped, or the clock is stopped (STOP)
  struct tm t = {};
  t.tm_sec = bcd(b[0] & 0x7F), t.tm_min = bcd(b[1] & 0x7F);
  // 12-hour mode: 12 AM is hour 0, 12 PM is 12 (taken as 24-hour BCD, 1 PM read as 21 and noon as 32)
  t.tm_hour = c & 0x02 ? bcd(b[2] & 0x1F) % 12 + (b[2] & 0x20 ? 12 : 0) : bcd(b[2] & 0x3F);
  t.tm_mday = bcd(b[3] & 0x3F), t.tm_mon = bcd(b[5] & 0x1F) - 1, t.tm_year = bcd(b[6]) + 100;
  if (t.tm_sec > 59 || t.tm_min > 59 || t.tm_hour > 23 || t.tm_mday < 1 || t.tm_mday > 31) return false;
  if (t.tm_mon < 0 || t.tm_mon > 11) return false;
  // As UTC, with no time zone: mktime goes by TZ — so the days since 1970 are counted by hand first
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
  // Control_1 first: running (STOP off) and in 24-hour mode. With STOP set the time was taken ("RTC written") and
  // then stood still; bits 0 (CAP_SEL) and 2 (an interrupt enable) stay as they are
  uint8_t c = 0;
  if (!halo_i2c_read(rtc, 0x00, &c, 1)) return false;
  if ((c & ~0x05) && !halo_i2c_write(rtc, 0x00, c & 0x05)) return false;
  // In one write starting at 0x04: the chip cannot roll over to the next second halfway through
  const uint8_t b[8] = {0x04, to_bcd(t.tm_sec), to_bcd(t.tm_min), to_bcd(t.tm_hour), to_bcd(t.tm_mday),
                        (uint8_t)t.tm_wday, to_bcd(t.tm_mon + 1), to_bcd(t.tm_year % 100)};
  ht_bus_lock();
  const bool ok = i2c_master_transmit(rtc, b, sizeof(b), 20) == ESP_OK;
  ht_bus_unlock();
  return ok;
}
