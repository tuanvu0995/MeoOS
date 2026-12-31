/* Wall clock. The platform only counts microseconds since boot; real time is that counter plus an
 * offset that somebody has to supply: "date -s", the SNTP client (net/ntp.c) or an app.
 * Until then the time is unknown and time_now() returns 0, so callers cannot mistake 1970 for now. */
#include "kernel.h"
#include "vfs.h"
#include "clock.h"
#include "alarm.h"
#include "rtc.h"
#include "tz.h"

#define TZ_FILE "/etc/timezone"
#define TZ_MAX  (14 * 3600)         /* real zones span -12:00 .. +14:00 */

static int64_t clock_offset_us;     /* epoch time minus time since boot */
static bool clock_known;
static int tz_seconds;              /* the fixed offset, when no zone is named */
static int tz_zone = -1;            /* a zone of the table in the image, -1 = the fixed offset */
static struct tz_table tz_zones;
static bool tz_zones_open;
static char tz_text[48];            /* what the file said */
static bool tz_loaded;

uint32_t time_steps_back, time_worst_back_us;      /* counted by platform_time_us(), include/hal.h */

uint64_t time_now_us(void)
{
    irq_state_t s = arch_irq_save();    /* a 64-bit offset is not written atomically on a 32-bit CPU */
    int64_t off = clock_offset_us;
    bool known = clock_known;
    arch_irq_restore(s);
    return known ? (uint64_t)((int64_t)platform_time_us() + off) : 0;
}

/* For the page user processes read the time from (proc/proc.c); callable from an interrupt */
int64_t clock_offset_us_get(bool *known)
{
    *known = clock_known;
    return clock_offset_us;
}

uint32_t time_now(void)
{
    return (uint32_t)(time_now_us() / 1000000u);
}

void time_set_us(uint64_t us)
{
    int64_t off = (int64_t)us - (int64_t)platform_time_us();
    irq_state_t s = arch_irq_save();
    int64_t jumped = clock_known && us ? off - clock_offset_us : 0;
    clock_offset_us = off;
    clock_known = us != 0;
    arch_irq_restore(s);
    alarm_clock_changed(jumped);        /* alarms follow the new time */
    rtc_sync(us / 1000000u);            /* the hardware clock follows, if the machine has one */
}

void time_set(uint32_t seconds)
{
    time_set_us((uint64_t)seconds * 1000000u);
}

/* ---- calendar ---- */
static bool leap(unsigned y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }

static unsigned month_days(unsigned y, unsigned m)
{
    static const uint8_t days[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    return m == 2 && leap(y) ? 29 : days[m - 1];
}

void time_to_date(uint32_t t, struct datetime *d)
{
    uint32_t days = t / 86400, rem = t % 86400;
    unsigned y = 1970, m = 1;
    d->hour = (uint8_t)(rem / 3600);
    d->minute = (uint8_t)(rem / 60 % 60);
    d->second = (uint8_t)(rem % 60);
    d->weekday = (uint8_t)((days + 4) % 7);         /* 1970-01-01 was a Thursday */
    for (;;) {                                      /* at most 136 rounds */
        uint32_t n = leap(y) ? 366 : 365;
        if (days < n) break;
        days -= n;
        y++;
    }
    while (days >= month_days(y, m)) days -= month_days(y, m++);
    d->year = (uint16_t)y;
    d->month = (uint8_t)m;
    d->day = (uint8_t)(days + 1);
}

bool date_to_time(const struct datetime *d, uint32_t *t)
{
    if (d->year < 1970 || d->year > 2105 || d->month < 1 || d->month > 12 || d->day < 1 ||
        d->day > month_days(d->year, d->month) || d->hour > 23 || d->minute > 59 || d->second > 59) return false;
    uint32_t days = 0;
    for (unsigned y = 1970; y < d->year; y++) days += leap(y) ? 366 : 365;
    for (unsigned m = 1; m < d->month; m++) days += month_days(d->year, m);
    days += d->day - 1u;
    *t = days * 86400u + d->hour * 3600u + d->minute * 60u + d->second;
    return true;
}

/* Up to max_digits decimal digits; returns the position after them or NULL */
static const char *digits(const char *s, int min_digits, int max_digits, unsigned *out)
{
    unsigned v = 0;
    int n = 0;
    while (n < max_digits && *s >= '0' && *s <= '9') { v = v * 10 + (unsigned)(*s++ - '0'); n++; }
    *out = v;
    return n >= min_digits ? s : NULL;
}

bool date_parse(const char *s, struct datetime *d)
{
    unsigned v[6] = { 0, 0, 0, 0, 0, 0 };
    static const char sep[5] = { '-', '-', ' ', ':', ':' };
    for (int i = 0; i < 6; i++) {
        if (!(s = digits(s, i ? 1 : 4, i ? 2 : 4, &v[i]))) return false;
        if (i == 5 || (i == 4 && !*s)) break;       /* the seconds are optional */
        if (*s != sep[i] && !(i == 2 && *s == 'T')) return false;
        s++;
    }
    if (*s) return false;
    d->year = (uint16_t)v[0];
    d->month = (uint8_t)v[1];
    d->day = (uint8_t)v[2];
    d->hour = (uint8_t)v[3];
    d->minute = (uint8_t)v[4];
    d->second = (uint8_t)v[5];
    d->weekday = 0;
    return v[1] < 256 && v[2] < 256 && v[3] < 256 && v[4] < 256 && v[5] < 256;
}

/* ---- time zone ---- */
/* "+07:00", "-0330", "+7", "UTC", "Z"; anything else counts as UTC */
static int parse_zone(const char *s)
{
    unsigned h = 0, m = 0;
    while (*s == ' ' || *s == '\t') s++;
    if (!strncmp(s, "UTC", 3) || !strncmp(s, "GMT", 3)) s += 3;
    if (*s != '+' && *s != '-') return 0;
    int sign = *s++ == '-' ? -1 : 1;
    const char *p = digits(s, 1, 2, &h);
    if (!p) return 0;
    if (*p == ':') p++;
    if (*p >= '0' && *p <= '9' && !(p = digits(p, 2, 2, &m))) return 0;
    if (*p && *p != '\n' && *p != '\r' && *p != ' ') return 0;
    int sec = (int)(h * 3600 + m * 60);
    return m > 59 || sec > TZ_MAX ? 0 : sign * sec;
}

static int find_zone(const char *name)
{
    if (!tz_zones_open) {
        size_t len;
        const void *data = tz_builtin(&len);
        if (tz_open(&tz_zones, data, len)) return -1;
        tz_zones_open = true;
    }
    return tz_find(&tz_zones, name);
}

/* /etc/timezone holds either the name of a zone of the table ("Europe/Berlin": daylight saving included) or a
 * fixed offset. A name the table does not have counts as UTC, as anything else that cannot be read. */
void time_zone_reload(void)
{
    char buf[sizeof(tz_text)];
    int fd = vfs_open(TZ_FILE, VO_READ), n = 0;
    if (fd >= 0) { n = vfs_read(fd, buf, sizeof(buf) - 1); vfs_close(fd); }
    if (n < 0) n = 0;
    while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ' || buf[n - 1] == '\t')) n--;
    buf[n] = 0;
    int zone = strchr(buf, '/') ? find_zone(buf) : -1;
    int fixed = zone < 0 ? parse_zone(buf) : 0;
    bool changed = tz_loaded && strcmp(buf, tz_text);
    irq_state_t s = arch_irq_save();
    tz_zone = zone;
    tz_seconds = fixed;
    strlcpy(tz_text, buf, sizeof(tz_text));
    tz_loaded = true;
    arch_irq_restore(s);
    if (changed) alarm_clock_changed(0);    /* local times of alarms moved; init is woken */
}

/* Seconds east of UTC at that instant */
static int offset_at(uint32_t utc)
{
    if (!tz_loaded) time_zone_reload();
    int zone = tz_zone;
    if (zone < 0) return tz_seconds;
    struct tz_time local;
    return tz_utc_to_local(&tz_zones, zone, utc, &local) ? 0 : local.utoff;
}

int time_zone(void)
{
    return offset_at(time_now());
}

uint32_t time_local(uint32_t t)
{
    int tz = offset_at(t);
    if (tz < 0 && t < (uint32_t)-tz) return 0;
    return t + (uint32_t)tz;
}

bool time_from_local(uint32_t local, uint32_t *utc)
{
    if (!tz_loaded) time_zone_reload();
    int zone = tz_zone;
    if (zone >= 0) {
        struct datetime d;
        time_to_date(local, &d);
        struct tz_time t = { .year = d.year, .month = d.month, .day = d.day, .hour = d.hour, .minute = d.minute,
                             .second = d.second };
        return !tz_local_to_utc(&tz_zones, zone, &t, utc);
    }
    if (tz_seconds > 0 && local < (uint32_t)tz_seconds) return false;
    *utc = local - (uint32_t)tz_seconds;
    return true;
}

int time_format(char *buf, size_t n, uint32_t t, bool utc)
{
    static const char names[] = "SunMonTueWedThuFriSatJanFebMarAprMayJunJulAugSepOctNovDec";
    struct datetime d;
    char zone[8] = "UTC";
    int tz = utc ? 0 : offset_at(t);
    if (tz) {
        unsigned a = (unsigned)(tz < 0 ? -tz : tz);
        if (a % 3600) ksnprintf(zone, sizeof(zone), "%c%02u:%02u", tz < 0 ? '-' : '+', a / 3600, a / 60 % 60);
        else ksnprintf(zone, sizeof(zone), "%c%02u", tz < 0 ? '-' : '+', a / 3600);
    }
    time_to_date(utc ? t : time_local(t), &d);
    char day[4], month[4];              /* ksnprintf has no "%.3s" */
    strlcpy(day, names + 3 * d.weekday, sizeof(day));
    strlcpy(month, names + 21 + 3 * (d.month - 1), sizeof(month));
    return ksnprintf(buf, n, "%s %s %2u %02u:%02u:%02u %s %u", day, month,
                     (unsigned)d.day, (unsigned)d.hour, (unsigned)d.minute, (unsigned)d.second, zone, (unsigned)d.year);
}
