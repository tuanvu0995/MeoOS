/* Commands around the wall clock: date, plus the table that lists timesync, ntpdate, crontab */
#include "kernel.h"
#include "shell.h"
#include "clock.h"
#include "rtc.h"
#include "alarm.h"
#include "tz.h"

#define USAGE (-2)

/* date [-u]                         print the time
 * date [-u] -s "YYYY-MM-DD HH:MM:SS"   set it (root); local time unless -u */
static int cmd_date(struct tty *t, int argc, char **argv)
{
    bool utc = false;
    const char *set = NULL;
    char buf[48];
    int i = 1;
    for (; i < argc && argv[i][0] == '-'; i++) {
        if (!strcmp(argv[i], "-u")) utc = true;
        else if (!strcmp(argv[i], "-s") && i + 1 < argc) {
            set = argv[++i];
            if (i + 1 < argc && argv[i + 1][0] != '-') {        /* date -s 2026-12-18 10:53:02 without quotes */
                ksnprintf(buf, sizeof(buf), "%s %s", set, argv[++i]);
                set = buf;
            }
        } else return USAGE;
    }
    if (i != argc) return USAGE;
    time_zone_reload();
    if (set) {
        struct datetime d;
        uint32_t when;
        if (current_task->uid) { tputs(t, "date: cannot set date: Operation not permitted\n"); return -1; }
        if (!date_parse(set, &d) || !date_to_time(&d, &when) || d.year < 2000 || d.year > 2099) {
            tprintf(t, "date: invalid date '%s' (expected YYYY-MM-DD HH:MM:SS, years 2000-2099)\n", set);
            return -1;
        }
        if (!utc && !time_from_local(when, &when)) { tputs(t, "date: that local time is out of range\n"); return -1; }
        time_set(when);
        time_format(buf, sizeof(buf), when, true);
        kprintf("[clock] time set by hand: %s\n", buf);
    }
    uint32_t now = time_now();
    if (!now) { tputs(t, "date: the time is not set (no answer from an NTP server yet; root can use date -s)\n"); return -1; }
    time_format(buf, sizeof(buf), now, utc);
    tprintf(t, "%s\n", buf);
    return 0;
}

/* alarm: reminders from the command line, kept in the alarm table under the app name "alarm".
 *   alarm                                   list them
 *   alarm in <seconds> <key> <title> [body]
 *   alarm at "YYYY-MM-DD HH:MM[:SS]" <key> <title> [body]      local time
 *   alarm daily <HH:MM> <key> <title> [body]
 *   alarm alert <seconds> <snooze minutes> <key> <title>       rings until it is answered; 0 minutes: no Snooze
 *   alarm stop <key> | alarm snooze <key>                      answer a ringing alarm, as its buttons do
 *   alarm cancel <key> */
static int cmd_alarm(struct tty *t, int argc, char **argv)
{
    static const char *const kinds[] = { "?", "at", "in", "daily" }, *const states[] = { "?", "armed", "no-clock", "ringing", "snoozed" };
    static struct alarm list[ALARM_PER_APP];        /* too large for the stack; one caller at a time is enough for a command */
    struct alarm a = { .flags = 0 };
    struct datetime d;
    char when[32];
    uint32_t n = 0;
    int uid = current_task->uid, r;
    if (argc == 1) {
        if ((r = alarm_list("alarm", uid, list, ALARM_PER_APP)) < 0) { tprintf(t, "alarm: error %d\n", r); return -1; }
        for (int i = 0; i < r; i++) {
            strlcpy(when, "-", sizeof(when));
            if (list[i].when) time_format(when, sizeof(when), (uint32_t)list[i].when, false);
            tprintf(t, "%-16s %-5s %-8s %-28s %s\n", list[i].key, kinds[list[i].kind & 3], states[list[i].state & 7 ? list[i].state : 0],
                    when, list[i].title);
        }
        return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "cancel")) r = alarm_cancel("alarm", uid, argv[2]);
    else if (argc == 3 && (!strcmp(argv[1], "stop") || !strcmp(argv[1], "snooze"))) {
        r = alarm_dismiss("alarm", uid, argv[2], argv[1][1] == 'n');
        if (r == ALARM_E_INVAL) { tputs(t, "alarm: it is not ringing, or it cannot snooze\n"); return -1; }
    }
    else if (argc < 5 || argc > 6) return USAGE;
    else {
        strlcpy(a.key, argv[3], sizeof(a.key));
        strlcpy(a.title, argv[4], sizeof(a.title));
        strlcpy(a.body, argc == 6 ? argv[5] : "", sizeof(a.body));
        uint32_t snooze = 0;
        if (!strcmp(argv[1], "alert") && argc == 6 && parse_u32(argv[2], &n) && parse_u32(argv[3], &snooze) && snooze <= 60) {
            a.kind = ALARM_RELATIVE;
            a.flags = ALARM_ALERT | ALARM_SOUND;
            a.snooze_min = (uint8_t)snooze;
            a.when = n;
            strlcpy(a.key, argv[4], sizeof(a.key));
            strlcpy(a.title, argv[5], sizeof(a.title));
            a.body[0] = 0;
        } else if (!strcmp(argv[1], "in") && parse_u32(argv[2], &n)) {
            a.kind = ALARM_RELATIVE;
            a.when = n;
        } else if (!strcmp(argv[1], "at") && date_parse(argv[2], &d) && date_to_time(&d, &n) && time_from_local(n, &n)) {
            a.kind = ALARM_WALL;
            a.when = n;
        } else if (!strcmp(argv[1], "daily") && strlen(argv[2]) == 5 && argv[2][2] == ':') {
            a.kind = ALARM_REPEAT;
            a.weekdays = 0x7f;
            a.minute_of_day = (uint16_t)(((argv[2][0] - '0') * 10 + argv[2][1] - '0') * 60 + (argv[2][3] - '0') * 10 + argv[2][4] - '0');
        } else return USAGE;
        r = alarm_set("alarm", uid, &a);
    }
    if (r < 0) tprintf(t, "alarm: %s\n", r == ALARM_E_NOENT ? "no alarm with that key" : r == ALARM_E_INVAL ? "a value is not valid" :
                       r == ALARM_E_NOSPC ? "too many alarms" : "the alarm store cannot be written");
    return r < 0 ? -1 : 0;
}

/* hwclock: show the hardware clock; -w writes the system time to it, -s sets the system time from it */
static int cmd_hwclock(struct tty *t, int argc, char **argv)
{
    static const char *const why[] = { "", "this machine has no hardware clock", "the hardware clock holds no usable time",
                                       "writing the hardware clock is not permitted on this machine" };
    char buf[40];
    uint64_t now = 0;
    int r;
    if (argc > 2 || (argc == 2 && strcmp(argv[1], "-w") && strcmp(argv[1], "-s"))) return USAGE;
    if (argc == 2 && current_task->uid) { tputs(t, "hwclock: Operation not permitted\n"); return -1; }
    if (argc == 2 && argv[1][1] == 'w') {
        if (!time_now()) { tputs(t, "hwclock: the system time is not set\n"); return -1; }
        r = rtc_write(time_now());
    } else {
        r = rtc_read(&now);
        if (r == RTC_OK && argc == 2) time_set((uint32_t)now);
    }
    if (r != RTC_OK) { tprintf(t, "hwclock: %s\n", why[-r]); return -1; }
    if (argc == 2 && argv[1][1] == 'w') return 0;
    time_format(buf, sizeof(buf), (uint32_t)now, true);
    tprintf(t, "%s\n", buf);
    return 0;
}

/* tz <Zone/Name> [utc-seconds]      the local time in an IANA zone, now or at the given UTC instant.
 * Reads the time zone table built into the image (docs/apps/clock.md); the system's own zone is not involved. */
static int cmd_tz(struct tty *t, int argc, char **argv)
{
    static const char *const days[7] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
    struct tz_table table;
    struct tz_time lt;
    size_t len;
    const void *data = tz_builtin(&len);
    uint32_t when = 0;

    if (argc < 2 || argc > 3) return USAGE;
    if (tz_open(&table, data, len) != 0) { tputs(t, "tz: the time zone table is damaged\n"); return -1; }
    int zone = tz_find(&table, argv[1]);
    if (zone < 0) { tprintf(t, "tz: unknown time zone '%s' (tzdata %s)\n", argv[1], tz_version(&table)); return -1; }
    if (argc == 3) {
        const char *s = argv[2];
        uint64_t v = 0;
        for (; *s >= '0' && *s <= '9' && v <= 0xffffffffu; s++) v = v * 10 + (uint64_t)(*s - '0');
        if (*s || s == argv[2] || v > 0xffffffffu) return USAGE;
        when = (uint32_t)v;
    } else if (!(when = time_now())) {
        tputs(t, "tz: the time is not set (give the UTC seconds as the second argument)\n");
        return -1;
    }
    tz_utc_to_local(&table, zone, when, &lt);
    int off = lt.utoff < 0 ? -lt.utoff : lt.utoff;
    tprintf(t, "%s %04d-%02d-%02d %02d:%02d:%02d %s (UTC%c%02d:%02d%s)\n", days[lt.weekday % 7], lt.year, lt.month,
            lt.day, lt.hour, lt.minute, lt.second, lt.abbr, lt.utoff < 0 ? '-' : '+', off / 3600, off / 60 % 60,
            lt.dst ? ", daylight saving" : "");
    return 0;
}

const struct cmd time_cmds[] = {
    { "date",    "[-u] [-s \"YYYY-MM-DD HH:MM:SS\"]", "print or set the date and time", cmd_date, 0 },
    { "alarm",   "[in <s> | at \"<date time>\" | daily <HH:MM>] <key> <title> [body] | alert <s> <snooze min> <key> <title> | stop|snooze|cancel <key>", "list or set reminders", cmd_alarm, 0 },
    { "hwclock", "[-w | -s]",       "show the hardware clock, write it (-w) or set the time from it (-s)", cmd_hwclock, 0 },
    { "tz",      "<Zone/Name> [utc-seconds]",       "print the local time in a time zone", cmd_tz, 0 },
    { "ntpdate", "[server[:port]]", "set the clock from an NTP server once", cmd_ntpdate, CMD_ROOT },
    { "crontab", "-l",              "list the scheduled jobs in /etc/crontab", cmd_crontab, 0 },
    { "timesync", "",               "sets the clock over NTP, retrying until it works (run by init)", cmd_timesync, CMD_ROOT },
    { NULL, NULL, NULL, NULL, 0 }
};
