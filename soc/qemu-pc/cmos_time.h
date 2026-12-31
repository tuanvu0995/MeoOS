/* What the CMOS clock's registers say, decoded (cmos_time.c). Pure: the same code is tested on the development
 * computer (tests/host/cmos_time_test.c). */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "clock.h"

#define CMOS_B_BINARY   (1u << 2)       /* status register B: the fields are binary, else BCD */
#define CMOS_B_24H      (1u << 1)       /* hours 0-23, else 1-12 with bit 7 of the hour for PM */

#define CMOS_YEAR_MIN   2024            /* a year outside this range is a clock nobody has set */
#define CMOS_YEAR_MAX   2099

struct cmos_time {
    uint8_t second, minute, hour, day, month, year;
    uint8_t century;                    /* 0: the machine has no century register; the century is then 20 */
    uint8_t status_b;
};

/* The date and time of 'raw', taken as UTC. false if a field is not what its format allows or the year is out of
 * range; whether the day exists in its month is for date_to_time() to say. */
bool cmos_time_decode(const struct cmos_time *raw, struct datetime *d);
