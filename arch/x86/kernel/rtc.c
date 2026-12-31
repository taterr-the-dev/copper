#include <kernel/time.h>
#include <drivers/io.h>

static uint8_t cmos_read(uint8_t reg) {
  outb(0x70, reg);
  return inb(0x71);
}

static unsigned bcd_to_bin(uint8_t v) {
  return (unsigned)(v & 0x0F) + (unsigned)((v >> 4) & 0x0F) * 10;
}

static int is_leap_year(unsigned year) {
  return (year % 4 == 0) && ((year % 100 != 0) || (year % 400 == 0));
}

uint64_t rtc_read_unix(void) {
  static const uint8_t mdays[12] = {
      31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};

  for (int attempt = 0; attempt < 10; attempt++) {
    while (cmos_read(0x0A) & 0x80)
      ;

    uint8_t sec_raw = cmos_read(0x00);
    uint8_t min_raw = cmos_read(0x02);
    uint8_t hour_raw = cmos_read(0x04);
    uint8_t day_raw = cmos_read(0x07);
    uint8_t month_raw = cmos_read(0x08);
    uint8_t year_raw = cmos_read(0x09);
    uint8_t century_raw = cmos_read(0x32);
    uint8_t status_b = cmos_read(0x0B);

    if (cmos_read(0x0A) & 0x80)
      continue;
    if (cmos_read(0x00) != sec_raw)
      continue;

    int binary = (status_b & 0x04) != 0;
    int mode24 = (status_b & 0x02) != 0;

    unsigned sec = binary ? sec_raw : bcd_to_bin(sec_raw);
    unsigned min = binary ? min_raw : bcd_to_bin(min_raw);
    int pm = (hour_raw & 0x80) != 0;
    unsigned hour = binary ? (hour_raw & 0x7F)
                           : bcd_to_bin(hour_raw & 0x7F);
    if (!mode24) {
      if (hour == 12)
        hour = 0;
      if (pm)
        hour += 12;
    }
    unsigned day = binary ? day_raw : bcd_to_bin(day_raw);
    unsigned month = binary ? month_raw : bcd_to_bin(month_raw);
    unsigned year = binary ? year_raw : bcd_to_bin(year_raw);
    unsigned century =
        binary ? century_raw : bcd_to_bin(century_raw);

    if (century < 19 || century > 99)
      century = (year < 70) ? 20 : 19;
    year += century * 100;

    if (month < 1 || month > 12 || day < 1 || hour > 23 || min > 59 ||
        sec > 59)
      return 0;

    unsigned max_day = mdays[month - 1];
    if (month == 2 && is_leap_year(year))
      max_day = 29;
    if (day > max_day || year < 1970)
      return 0;

    uint64_t days = 0;
    for (unsigned y = 1970; y < year; y++)
      days += 365 + (is_leap_year(y) ? 1 : 0);
    for (unsigned m = 1; m < month; m++) {
      days += mdays[m - 1];
      if (m == 2 && is_leap_year(year))
        days++;
    }
    days += day - 1;
    return ((days * 24 + hour) * 60 + min) * 60 + sec;
  }
  return 0;
}
