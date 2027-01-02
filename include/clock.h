/* Wall clock: real time on top of the monotonic platform timer. See docs/system/time.md. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* Times are seconds since 1970-01-01 00:00:00 UTC in 32 unsigned bits (good until the year 2106).
 * 0 always means "unknown": nothing has set the clock since boot. */
struct datetime {
    uint16_t year;                      /* 1970.. */
    uint8_t  month, day;                /* 1-12, 1-31 */
    uint8_t  hour, minute, second;
    uint8_t  weekday;                   /* 0 = Sunday; ignored by date_to_time() */
};

#define TIME_MIN_SANE 1735689600u       /* 2025-01-01: an older time from the network is treated as wrong */
#define TIME_MAX_SANE 4102444800u       /* 2100-01-01 */

uint32_t time_now(void);                            /* UTC seconds, 0 while the time is unknown */
uint64_t time_now_us(void);                         /* the same in microseconds */
void     time_set(uint32_t seconds);                /* set the clock (0 makes it unknown again) */
void     time_set_us(uint64_t microseconds);
void     time_to_date(uint32_t t, struct datetime *d);
bool     date_to_time(const struct datetime *d, uint32_t *t);   /* false if a field is out of range */
bool     date_parse(const char *s, struct datetime *d);         /* "YYYY-MM-DD HH:MM[:SS]" */

/* The time zone, read from /etc/timezone: the name of a zone of the table in the image ("Europe/Berlin", with
 * daylight saving) or a fixed offset from UTC ("+07:00", "-0330", "UTC") */
/* The zone of a system nobody has set one on: what a new /etc/timezone holds and what the setting "time.zone"
 * reads until it is set */
#define TIME_ZONE_DEFAULT "+00:00"
int      time_zone(void);                           /* seconds east of UTC, now */
void     time_zone_reload(void);                    /* read the file again */
uint32_t time_local(uint32_t t);                    /* shift a UTC time into the zone, for time_to_date() */
/* The other way, for a local time somebody typed or set. A time the clocks skip becomes the first instant
 * after the gap, one that happens twice its first occurrence. false if it cannot be expressed. */
bool     time_from_local(uint32_t local, uint32_t *utc);
/* "Fri Dec 18 10:53:02 +07 2026" (local) or "... UTC 2026" (utc); returns the length. buf: 32 bytes or more. */
int      time_format(char *buf, size_t n, uint32_t t, bool utc);

/* ---- cron times (kernel/cron.c): /etc/crontab and the "timer" of a service ---- */
struct cron_schedule {
    uint64_t minutes;                   /* bit n set = runs at minute n */
    uint32_t hours, days, months;
    uint8_t  weekdays;
    bool any_day, any_weekday;
};
const char *cron_parse(const char *s, struct cron_schedule *sc);     /* five fields; returns what follows, or NULL */
bool cron_matches(const struct cron_schedule *sc, const struct datetime *d);
bool cron_minute(struct datetime *d, uint32_t *wait_ms);            /* for init only, see kernel/cron.c */
void cron_run_crontab(const struct datetime *d);                    /* for init only */

/* ---- services and commands built on the clock (net/ntp.c, kernel/cron.c, shell/cmd_time.c) ---- */
struct tty;
int ntp_query(const char *server, uint64_t *epoch_us, char *err, int errmax);   /* "host[:port]"; 0 or -1 */
int cmd_timesync(struct tty *t, int argc, char **argv);
void time_sync_now(void);                   /* ask the server now; nothing while "time.auto" is off */
int time_sync_state(void);                  /* TIME_SYNC_* of include/c3os_syscall.h */
int time_server_set(const char *server);    /* "host[:port]", "" = the default; 0 or -1 */
int cmd_ntpdate(struct tty *t, int argc, char **argv);
int cmd_crontab(struct tty *t, int argc, char **argv);
