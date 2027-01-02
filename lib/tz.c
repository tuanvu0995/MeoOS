/* Time zone table reader (include/tz.h). The table layout is in docs/apps/clock.md and is written by
 * tools/mktz.py; rust/meokit/src/tz.rs reads the same bytes, so a change here is a change there.
 *
 * Freestanding: no allocation, no kernel calls, no state. tz_open() checks every offset once, so the
 * lookups only guard what depends on their arguments. All multi-byte values are little-endian and are
 * read a byte at a time: the table need not be aligned. Checked on the host by tools/tz-test.py. */
#include "tz.h"

#define HEADER_SIZE 48
#define FORMAT_VERSION 1
#define TYPE_SIZE 12                    /* int32 offset, uint8 dst, char abbr[7] */
#define DAY 86400

static uint32_t rd16(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8; }
static uint32_t rd32(const uint8_t *p) { return rd16(p) | rd16(p + 2) << 16; }

static const char *str_at(const struct tz_table *t, uint32_t off)
{
    return (const char *)t->data + t->str + off;
}

/* A section of count records of size bytes each must lie inside the buffer. */
static int inside(const struct tz_table *t, uint32_t off, uint32_t count, uint32_t size)
{
    return off <= t->len && (uint64_t)count * size <= t->len - off;
}

int tz_open(struct tz_table *t, const void *data, size_t len)
{
    const uint8_t *p = data;

    if (!t || !p || len < HEADER_SIZE || len > 0x7fffffff) return -1;
    if (p[0] != 'C' || p[1] != '3' || p[2] != 'T' || p[3] != 'Z' || rd16(p + 4) != FORMAT_VERSION) return -1;
    t->data = p;
    t->len = (uint32_t)len;
    t->nzones = (uint16_t)rd16(p + 6);
    t->nhist = (uint16_t)rd16(p + 8);
    t->ncities = (uint16_t)rd16(p + 10);
    t->zones = rd32(p + 12);
    t->hist = rd32(p + 16);
    t->cities = rd32(p + 20);
    t->str = rd32(p + 24);
    t->str_len = rd32(p + 28);
    if (p[HEADER_SIZE - 1] != 0) return -1;                             /* the version text ends */
    if (!inside(t, t->zones, t->nzones, 4) || !inside(t, t->hist, t->nhist, 4)) return -1;
    if (!inside(t, t->cities, t->ncities, 6) || !inside(t, t->str, t->str_len, 1)) return -1;
    if (t->str_len == 0 || p[t->str + t->str_len - 1] != 0) return -1;  /* so every string ends */

    for (uint32_t i = 0; i < t->nzones; i++) {
        const uint8_t *z = p + t->zones + 4 * i;
        if (rd16(z) >= t->str_len || rd16(z + 2) >= t->nhist) return -1;
    }
    for (uint32_t i = 0; i < t->nhist; i++) {
        uint32_t off = rd32(p + t->hist + 4 * i);
        if (!inside(t, off, 1, 4)) return -1;
        uint32_t ntrans = rd16(p + off), ntypes = p[off + 2];
        if (ntypes == 0 || !inside(t, off, 1, 4 + ntypes * TYPE_SIZE + ntrans * 5)) return -1;
        for (uint32_t k = 0; k < ntypes; k++)                           /* abbreviations end */
            if (p[off + 4 + k * TYPE_SIZE + TYPE_SIZE - 1] != 0) return -1;
    }
    for (uint32_t i = 0; i < t->ncities; i++) {
        const uint8_t *c = p + t->cities + 6 * i;
        if (rd16(c) >= t->str_len || rd16(c + 2) >= t->str_len || rd16(c + 4) >= t->nzones) return -1;
    }
    return 0;
}

const char *tz_version(const struct tz_table *t)
{
    return (const char *)t->data + 40;
}

int tz_zone_count(const struct tz_table *t)
{
    return t->nzones;
}

const char *tz_zone_name(const struct tz_table *t, int zone)
{
    if (zone < 0 || zone >= t->nzones) return NULL;
    return str_at(t, rd16(t->data + t->zones + 4 * (uint32_t)zone));
}

int tz_find(const struct tz_table *t, const char *name)
{
    int lo = 0, hi = t->nzones - 1;

    while (name && lo <= hi) {
        int mid = (lo + hi) / 2;
        const unsigned char *a = (const unsigned char *)name;
        const unsigned char *b = (const unsigned char *)tz_zone_name(t, mid);
        while (*a && *a == *b) {
            a++;
            b++;
        }
        if (*a == *b) return mid;
        if (*a < *b) hi = mid - 1;
        else lo = mid + 1;
    }
    return -1;
}

/* One zone's record: its types, the times of its changes (ascending) and the type each change starts. */
struct hist {
    const uint8_t *types, *times, *index;
    uint32_t ntrans, ntypes;
};

static int hist_get(const struct tz_table *t, int zone, struct hist *h)
{
    if (zone < 0 || zone >= t->nzones) return -1;
    const uint8_t *r = t->data + rd32(t->data + t->hist + 4 * rd16(t->data + t->zones + 4 * (uint32_t)zone + 2));
    h->ntrans = rd16(r);
    h->ntypes = r[2];
    h->types = r + 4;
    h->times = h->types + h->ntypes * TYPE_SIZE;
    h->index = h->times + h->ntrans * 4;
    return 0;
}

/* The type in effect in segment seg: 0 is before the first change, k is from change k-1 on. */
static const uint8_t *seg_type(const struct hist *h, uint32_t seg)
{
    uint32_t k = seg ? h->index[seg - 1] : 0;
    return h->types + (k < h->ntypes ? k : 0) * TYPE_SIZE;
}

/* The segment that holds a UTC instant: the number of changes at or before it. */
static uint32_t seg_of(const struct hist *h, int64_t utc)
{
    uint32_t lo = 0, hi = h->ntrans;

    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if ((int64_t)rd32(h->times + 4 * mid) <= utc) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

/* Days since 1970-01-01 <-> civil date, proleptic Gregorian (the usual era-based method). */
static int64_t days_from_civil(int64_t y, int m, int d)
{
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    return era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
}

static void civil_from_days(int64_t z, struct tz_time *out)
{
    z += 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    int64_t doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    int64_t mp = (5 * doy + 2) / 153;
    int m = (int)(mp < 10 ? mp + 3 : mp - 9);
    out->day = (uint8_t)(doy - (153 * mp + 2) / 5 + 1);
    out->month = (uint8_t)m;
    out->year = (uint16_t)(yoe + era * 400 + (m <= 2));
}

int tz_utc_to_local(const struct tz_table *t, int zone, uint32_t utc, struct tz_time *out)
{
    struct hist h;

    if (hist_get(t, zone, &h) < 0) return -1;
    const uint8_t *ty = seg_type(&h, seg_of(&h, utc));
    out->utoff = (int32_t)rd32(ty);
    out->dst = ty[4] != 0;
    for (int i = 0; i <= TZ_ABBR_MAX; i++) out->abbr[i] = (char)ty[5 + i];

    int64_t local = (int64_t)utc + out->utoff;
    int64_t days = (local >= 0 ? local : local - (DAY - 1)) / DAY;
    int32_t rem = (int32_t)(local - days * DAY);
    civil_from_days(days, out);
    out->hour = (uint8_t)(rem / 3600);
    out->minute = (uint8_t)(rem / 60 % 60);
    out->second = (uint8_t)(rem % 60);
    out->weekday = (uint8_t)(((days % 7) + 11) % 7);                    /* 1970-01-01 was a Thursday */
    return 0;
}

static int days_in_month(int year, int month)
{
    static const uint8_t n[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    return month == 2 && year % 4 == 0 && (year % 100 != 0 || year % 400 == 0) ? 29 : n[month - 1];
}

int tz_local_to_utc(const struct tz_table *t, int zone, const struct tz_time *local, uint32_t *utc)
{
    struct hist h;

    if (hist_get(t, zone, &h) < 0) return -1;
    if (local->year < 1970 || local->month < 1 || local->month > 12 || local->day < 1 ||
        local->day > days_in_month(local->year, local->month) ||
        local->hour > 23 || local->minute > 59 || local->second > 59) return -1;
    int64_t want = days_from_civil(local->year, local->month, local->day) * DAY +
                   local->hour * 3600 + local->minute * 60 + local->second;

    /* Walk the segments in time order, starting a day early (no zone is a day away from UTC), and take
     * the first one that shows the wanted local time. If a segment starts after that time on its own
     * clock, the time fell into the gap in front of it: the answer is the segment's first instant. */
    int64_t found = -1;
    for (uint32_t seg = seg_of(&h, want - DAY); seg <= h.ntrans; seg++) {
        int64_t u = want - (int32_t)rd32(seg_type(&h, seg));
        int64_t start = seg ? (int64_t)rd32(h.times + 4 * (seg - 1)) : INT64_MIN;
        if (seg < h.ntrans && u >= (int64_t)rd32(h.times + 4 * seg)) continue;     /* a later segment */
        found = u >= start ? u : start;
        break;
    }
    if (found < 0 || found > 0xffffffffll) return -1;
    *utc = (uint32_t)found;
    return 0;
}

int tz_city_count(const struct tz_table *t)
{
    return t->ncities;
}

int tz_city(const struct tz_table *t, int index, struct tz_city *out)
{
    if (index < 0 || index >= t->ncities) return -1;
    const uint8_t *c = t->data + t->cities + 6 * (uint32_t)index;
    out->name = str_at(t, rd16(c));
    out->country = str_at(t, rd16(c + 2));
    out->zone = (int)rd16(c + 4);
    return 0;
}
