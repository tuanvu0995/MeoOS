/* Time zone table reader: IANA zone names, UTC <-> local time with daylight saving. See docs/apps/clock.md.
 *
 * The table is built on the host by tools/mktz.py and covers the years 2000 to 2040. The reader does not
 * own the bytes: the caller passes a pointer and a length and keeps them valid while the handle is in use.
 * Nothing here allocates, blocks, keeps state or uses floating point; every function may be called from
 * any task at any time. Stack use is under 100 bytes per call. */
#pragma once
#include <stdint.h>
#include <stddef.h>

#define TZ_ABBR_MAX 6                   /* characters in a zone abbreviation ("+0530", "AEDT") */

/* A checked table. Filled in by tz_open(); the fields are private to lib/tz.c. */
struct tz_table {
    const uint8_t *data;
    uint32_t len;
    uint16_t nzones, nhist, ncities;
    uint32_t zones, hist, cities, str, str_len;
};

/* Local time in one zone. tz_local_to_utc() reads year to second and ignores the rest. */
struct tz_time {
    uint16_t year;                      /* 1970.. */
    uint8_t  month, day;                /* 1-12, 1-31 */
    uint8_t  hour, minute, second;
    uint8_t  weekday;                   /* 0 = Sunday */
    int32_t  utoff;                     /* seconds east of UTC, daylight saving included */
    uint8_t  dst;                       /* 1 while daylight saving time is in effect */
    char     abbr[TZ_ABBR_MAX + 1];     /* "CEST", "+07", NUL-terminated */
};

/* One row of the city list. The pointers lead into the table. */
struct tz_city {
    const char *name, *country;
    int zone;
};

/* The table built into the system image: read-only, valid for ever. Pass it to tz_open(). Only in the
 * kernel image (lib/tz_builtin.c); everything else in this header works on any bytes. */
const void *tz_builtin(size_t *len);

/* Check a table and fill in the handle. 0, or -1 if the bytes are not a table this reader understands
 * (wrong magic or version, or any offset outside the buffer). After 0 the other functions cannot read
 * outside the buffer, whatever the table holds. */
int tz_open(struct tz_table *t, const void *data, size_t len);

/* The tzdata release the table was built from ("2026f"). */
const char *tz_version(const struct tz_table *t);

/* Zones are numbered 0..tz_zone_count()-1 in the byte order of their names. The numbers belong to one
 * table build: store the name, not the number. */
int tz_zone_count(const struct tz_table *t);
const char *tz_zone_name(const struct tz_table *t, int zone);       /* NULL for a bad number */
int tz_find(const struct tz_table *t, const char *name);            /* exact IANA name -> zone, or -1 */

/* UTC seconds since 1970 -> local time in the zone. 0, or -1 for a bad zone number. Before 2000 the zone's
 * state at 2000-01-01 is used, after 2040 its state at the end of 2040. */
int tz_utc_to_local(const struct tz_table *t, int zone, uint32_t utc, struct tz_time *out);

/* Local time in the zone -> UTC seconds. A local time that the clocks skip (daylight saving starts) gives
 * the first instant after the gap; a local time that happens twice (daylight saving ends) gives its first
 * occurrence. 0, or -1 for a bad zone number, a field out of range or a result outside 1970..2106. */
int tz_local_to_utc(const struct tz_table *t, int zone, const struct tz_time *local, uint32_t *utc);

/* The city list, sorted by name without regard to case. 0, or -1 for a bad index. */
int tz_city_count(const struct tz_table *t);
int tz_city(const struct tz_table *t, int index, struct tz_city *out);
