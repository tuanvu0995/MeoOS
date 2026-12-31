/* The times of cron: the lines of /etc/crontab and the "timer" lines of services.
 *
 *     # minute hour day-of-month month day-of-week  command
 *     0 3 * * *       reboot
 *     0,30 8-18 * * 1-5   echo tick >> /var/log/ticks
 *
 * Each field is "*", a number, a range "a-b", a list "a,b-c", each optionally with a step
 * ("*" "/n", "a-b/n"). Times are local (/etc/timezone). Day-of-week: 0 or 7 = Sunday.
 * As in every cron, when both day fields are restricted a day that matches either one counts.
 *
 * There is no crond task: init asks cron_minute() whether a new minute has begun, then runs what
 * matches. The file is read again every minute, so an edit takes effect at once, and the only state
 * is the number of the last minute that has been handled. */
#include "kernel.h"
#include "vfs.h"
#include "shell.h"
#include "clock.h"

#define CRONTAB       "/etc/crontab"
#define CRONTAB_MAX   2048          /* bytes of the file that are read */
#define CRON_BACK_MAX 60            /* minutes: a smaller step back of the clock is waited out */
#define USAGE (-2)

/* One field into a bit set. Returns the position after it, or NULL if it is malformed. */
static const char *parse_field(const char *s, unsigned lo, unsigned hi, uint64_t *set, bool *star)
{
    *set = 0;
    *star = false;
    for (;;) {
        uint32_t a = lo, b = hi, step = 1;
        char word[12];
        size_t n = strspn(s, "0123456789");
        if (*s == '*') { s++; *star = true; }
        else {
            if (!n || n >= sizeof(word)) return NULL;
            memcpy(word, s, n); word[n] = 0;
            if (!parse_u32(word, &a)) return NULL;
            s += n;
            b = a;
            if (*s == '-') {
                n = strspn(++s, "0123456789");
                if (!n || n >= sizeof(word)) return NULL;
                memcpy(word, s, n); word[n] = 0;
                if (!parse_u32(word, &b)) return NULL;
                s += n;
            }
        }
        if (*s == '/') {
            n = strspn(++s, "0123456789");
            if (!n || n >= sizeof(word)) return NULL;
            memcpy(word, s, n); word[n] = 0;
            if (!parse_u32(word, &step) || !step) return NULL;
            s += n;
            if (b == a && !*star) b = hi;           /* "5/15" means 5-max/15 */
        }
        if (a < lo || b > hi || a > b) return NULL;
        for (uint32_t v = a; v <= b; v += step) *set |= 1ull << v;
        if (*s != ',') break;
        s++;
        *star = false;                              /* a list is a restriction even with a star in it */
    }
    return *s == ' ' || *s == '\t' || !*s ? s : NULL;
}

/* Parse the five time fields; returns what follows them (the command, "" if there is none) or NULL */
const char *cron_parse(const char *s, struct cron_schedule *sc)
{
    uint64_t set[5];
    bool star[5];
    static const uint8_t lo[5] = { 0, 0, 1, 1, 0 }, hi[5] = { 59, 23, 31, 12, 7 };
    for (int i = 0; i < 5; i++) {
        s += strspn(s, " \t");
        if (!(s = parse_field(s, lo[i], hi[i], &set[i], &star[i]))) return NULL;
    }
    s += strspn(s, " \t");
    sc->minutes = set[0];
    sc->hours = (uint32_t)set[1];
    sc->days = (uint32_t)set[2];
    sc->months = (uint32_t)set[3];
    sc->weekdays = (uint8_t)((set[4] | set[4] >> 7) & 0x7F);    /* 7 is Sunday too */
    sc->any_day = star[2];
    sc->any_weekday = star[4];
    return s;
}

bool cron_matches(const struct cron_schedule *sc, const struct datetime *d)
{
    if (!(sc->minutes >> d->minute & 1) || !(sc->hours >> d->hour & 1) || !(sc->months >> d->month & 1)) return false;
    bool day = sc->days >> d->day & 1, weekday = sc->weekdays >> d->weekday & 1;
    if (sc->any_day || sc->any_weekday) return day && weekday;
    return day || weekday;
}

/* Root runs whatever this file says, so it must be root's file and nobody else may write it */
static bool crontab_trusted(void)
{
    struct vstat st;
    static bool warned;
    if (vfs_stat(CRONTAB, &st)) { warned = false; return false; }      /* no file: nothing to do */
    if (st.type == VT_FILE && st.uid == 0 && !(st.mode & 022)) { warned = false; return true; }
    if (!warned) kprintf("[crond] %s ignored: it must belong to root and not be writable by others\n", CRONTAB);
    warned = true;
    return false;
}

/* Read the crontab and run every line that matches the minute; run == false only checks it.
 * Returns the number of bad lines (reported on t if given). */
static int scan(const struct datetime *now, bool run, struct tty *t)
{
    static uint32_t reported;       /* checksum of the last file whose errors went to the log */
    char *buf = kmalloc(CRONTAB_MAX + 1);
    int fd = buf ? vfs_open(CRONTAB, VO_READ) : -1, n = 0, lineno = 0, bad = 0;
    uint32_t sum = 0;
    if (fd >= 0) { n = vfs_read(fd, buf, CRONTAB_MAX); vfs_close(fd); }
    if (n <= 0) { kfree(buf); return 0; }
    buf[n] = 0;
    for (int i = 0; i < n; i++) sum = sum * 31 + (uint8_t)buf[i];
    bool log = run && sum != reported;
    if (n == CRONTAB_MAX) {         /* the last line may be cut in the middle: never run half a command */
        char *nl = strrchr(buf, '\n');
        if (nl) nl[1] = 0; else buf[0] = 0;
        if (log) kprintf("[crond] %s is longer than %d bytes, the rest is ignored\n", CRONTAB, CRONTAB_MAX);
    }
    for (char *line = buf, *next; *line; line = next) {
        struct cron_schedule sc;
        next = strchr(line, '\n');
        if (next) *next++ = 0; else next = line + strlen(line);
        lineno++;
        size_t len = strlen(line);
        while (len && (line[len - 1] == '\r' || line[len - 1] == ' ' || line[len - 1] == '\t')) line[--len] = 0;
        line += strspn(line, " \t");
        if (!*line || *line == '#') continue;
        const char *cmd = cron_parse(line, &sc);
        if (!cmd || !*cmd) {
            bad++;
            if (t) tprintf(t, "crontab: line %d is not valid: %s\n", lineno, line);
            if (log) kprintf("[crond] %s line %d is not valid, skipped\n", CRONTAB, lineno);
            continue;
        }
        if (!run || !cron_matches(&sc, now)) continue;
        if (shell_spawn(cmd, &console_tty, "cron") < 0) kprintf("[crond] cannot start: %s\n", cmd);
    }
    if (run) reported = sum;
    kfree(buf);
    return bad;
}

/* Has a new minute begun since the last call that said so? *wait_ms: the time to the next minute, 0 while
 * the time is unknown (init is woken when the clock is set). The rules:
 *  - time unknown: nothing happens at all;
 *  - time appears or jumps forward (NTP after boot, "date -s"): only the current minute counts,
 *    the minutes that were skipped are not made up for - a job for 03:00 does not run at 09:17;
 *  - time steps back a little (NTP correction across a minute boundary): wait until the clock
 *    passes the handled minute again, so that no minute runs twice;
 *  - time steps back a lot: that is a new setting of the clock, start again from there. */
bool cron_minute(struct datetime *d, uint32_t *wait_ms)
{
    static uint32_t last;
    uint32_t now = time_now();
    *wait_ms = 0;
    if (!now) return false;
    *wait_ms = (uint32_t)((60000000u - time_now_us() % 60000000u) / 1000u) + 1;    /* zones are whole minutes */
    uint32_t minute = time_local(now) / 60;
    if (minute == last) return false;
    if (minute < last && last - minute <= CRON_BACK_MAX) return false;
    time_zone_reload();                     /* once a minute: /etc/timezone may have been edited */
    minute = time_local(now) / 60;
    last = minute;
    time_to_date(time_local(now), d);
    return true;
}

/* Run the lines of the crontab that match this minute */
void cron_run_crontab(const struct datetime *d)
{
    if (crontab_trusted()) scan(d, true, NULL);
}

/* crontab -l: print the table (and point out lines crond will skip). Edit it with vi. */
int cmd_crontab(struct tty *t, int argc, char **argv)
{
    char buf[128];
    int n;
    if (argc != 2 || strcmp(argv[1], "-l")) return USAGE;
    int fd = vfs_open(CRONTAB, VO_READ);
    if (fd < 0) { tprintf(t, "crontab: %s: %s\n", CRONTAB, vfs_strerror(fd)); return -1; }
    while ((n = vfs_read(fd, buf, sizeof(buf))) > 0) t->write(t, buf, n);
    vfs_close(fd);
    struct datetime none = { 0 };
    return scan(&none, false, t) ? -1 : 0;
}
