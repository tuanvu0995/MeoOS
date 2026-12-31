/* cmos_time.h */
#include "cmos_time.h"

/* A field in the format status register B names; false if it is not a number in it */
static bool number(uint8_t v, bool binary, unsigned *out)
{
    if (binary) { *out = v; return true; }
    if ((v & 0x0f) > 9 || (v >> 4) > 9) return false;
    *out = (unsigned)(v >> 4) * 10 + (v & 0x0f);
    return true;
}

bool cmos_time_decode(const struct cmos_time *raw, struct datetime *d)
{
    bool binary = raw->status_b & CMOS_B_BINARY, h24 = raw->status_b & CMOS_B_24H;
    bool pm = !h24 && (raw->hour & 0x80);
    unsigned second, minute, hour, day, month, year, century = 20;
    if (!number(raw->second, binary, &second) || !number(raw->minute, binary, &minute) ||
        !number(h24 ? raw->hour : (uint8_t)(raw->hour & 0x7f), binary, &hour) || !number(raw->day, binary, &day) ||
        !number(raw->month, binary, &month) || !number(raw->year, binary, &year))
        return false;
    /* the century register is BCD on the machines that have one, whatever register B says of the others */
    if (raw->century && !number(raw->century, false, &century)) return false;
    if (!h24) {
        if (hour < 1 || hour > 12) return false;
        hour = hour % 12 + (pm ? 12 : 0);                   /* 12 AM is 0:00, 12 PM is 12:00 */
    }
    if (second > 59 || minute > 59 || hour > 23 || day < 1 || day > 31 || month < 1 || month > 12 || year > 99)
        return false;
    year += century * 100;
    if (year < CMOS_YEAR_MIN || year > CMOS_YEAR_MAX) return false;
    *d = (struct datetime){ .year = (uint16_t)year, .month = (uint8_t)month, .day = (uint8_t)day,
                            .hour = (uint8_t)hour, .minute = (uint8_t)minute, .second = (uint8_t)second };
    return true;
}
