/* Alarm table (include/alarm.h; design: docs/system/services-design.md section 17; use: docs/system/alarms.md).
 *
 * Everything that reads or writes the table and the store runs in the init task. Other tasks call the
 * alarm_* functions, which take init's request slot, put their arguments into 'stage' (the slot is the
 * lock on it) and let init run the operation. init also calls alarm_poll() on every pass: it fires what
 * is due and says how long init may sleep, so there is one armed deadline and no polling.
 *
 * An entry belongs to an app id and an origin (enum alarm_origin): a package and a system program with the
 * same id have separate entries. An entry whose program is gone, or is no longer of that origin, is dropped
 * without being shown: checked when a user's store is taken up (boot, session start) and when the entry is
 * due. alarm_app_removed() deletes a removed package's entries at once, for every user.
 *
 * Store: /var/alarms/<uid>.db, one file per user: a 16-byte header (version 2) and up to ALARM_PER_USER
 * records of 232 bytes (app id, origin, struct alarm). A file of another version is ignored. Written whole to "<uid>.db.new" and renamed. In the file, 'when' is the
 * fire time in UTC seconds; 'reserved' marks the other cases:
 *   COUNTING   a relative entry set since this boot: it counts elapsed time, so 'when' is moved along when the clock
 *              is set. After a reboot only the wall clock tells how long it was, and it becomes ON_CLOCK
 *   ON_UPTIME  a relative entry set while the clock was unknown: 'when' is seconds since this boot
 *   LOST       the same after a reboot (the header's boot id differs): its countdown is gone
 *
 * An ALERT entry rings: its notification stays, with Stop and (if it can snooze) Snooze, until it is answered
 * or ALARM_RING_SECONDS have passed, which makes it a missed one. While it rings or is snoozed it stays in the
 * store with that state; which notification belongs to it and when the snooze ends is kept in memory only
 * (rings[]), so after a restart or a change of session such an entry is one that nobody answered.
 *
 * Local times go through kernel/clock.c, which knows the zone of /etc/timezone, daylight saving included. */
#include "kernel.h"
#include "vfs.h"
#include "pathbuf.h"
#include "clock.h"
#include "notify.h"
#include "proc.h"
#include "service.h"
#include "alarm.h"
#ifdef CONFIG_AUDIO
#include "audio.h"
#endif

#define STORE_DIR    "/var/alarms"
#define MISSED_AFTER 60         /* seconds late after which an entry is reported as missed instead of fired */
#define WAIT_MAX_S   86400u     /* init looks again at least this often while something is armed */
#define RETRY_S      2          /* after a reminder was refused for the moment (the rate limit) */
#define ALERT_RETRY_S 60        /* after an alert found no place among the live notifications */
#define ANSWER_S     5          /* how long an answer may still be on its way when its notification is gone */

enum { ON_CLOCK = 0, ON_UPTIME = 1, LOST = 2, COUNTING = 3 };   /* struct alarm.reserved inside the store */
/* 'when' is a time of the wall clock */
static bool on_clock(const struct alarm *a) { return a->reserved == ON_CLOCK || a->reserved == COUNTING; }

struct record { char app[ALARM_APP_MAX]; uint8_t origin; uint8_t zero[7]; struct alarm a; };
#define STORE_VERSION 2
struct header { char magic[4]; uint16_t version, count, record_size, boot; uint32_t sum; };
_Static_assert(sizeof(struct alarm) == 192 && sizeof(struct record) == 232 && sizeof(struct header) == 16, "store layout");

struct armed { char app[ALARM_APP_MAX]; char key[ALARM_KEY_MAX]; uint32_t due; };      /* due: seconds since boot */

static struct armed armed[ALARM_ARMED];     /* the session user's next entries, earliest first */
static int narmed;
static int session_uid = -1;
static uint16_t boot_id;                    /* tells this boot's ON_UPTIME entries from older ones */
static volatile bool clock_dirty;           /* alarm_clock_changed() was called */
static int64_t clock_jumped_us;             /* how far the clock was moved and the stores not yet with it */
static void follow_clock(void);
static uint32_t retry_at;                   /* second since boot at which to try a refused entry again, 0 = none */

enum { OP_SET, OP_CANCEL, OP_LIST, OP_DISMISS, OP_SESSION_START, OP_SESSION_END, OP_USER_REMOVED, OP_APP_REMOVED };
static struct {                             /* arguments and results of the request in progress */
    int op, uid, arg, origin;
    char app[ALARM_APP_MAX], key[ALARM_KEY_MAX];
    struct alarm a;
    struct alarm out[ALARM_PER_APP];
} stage;

static uint32_t uptime(void) { return (uint32_t)(platform_time_us() / 1000000u); }

static void retry_in(uint32_t seconds)
{
    uint32_t at = uptime() + seconds;
    if (!retry_at || at < retry_at) retry_at = at;
}

/* ---- local time (kernel/clock.c knows the zone) ---- */

static int zone_to_local(uint64_t utc, struct datetime *local)
{
    time_to_date(time_local((uint32_t)utc), local);
    return 0;
}

static int zone_to_utc(const struct datetime *local, uint64_t *utc)
{
    uint32_t t, u;
    if (!date_to_time(local, &t) || !time_from_local(t, &u)) return -1;
    *utc = u;
    return 0;
}

/* The next time after 'now' at which a repeating entry fires: its minute of the day, local time, on the
 * next day its weekday mask allows (any day if the mask is empty). */
static uint64_t next_repeat(const struct alarm *a, uint64_t now)
{
    struct datetime d;
    uint32_t midnight;
    uint64_t t;
    zone_to_local(now, &d);
    d.hour = d.minute = d.second = 0;
    if (!date_to_time(&d, &midnight)) return 0;
    for (uint32_t day = 0; day < 9; day++) {
        time_to_date(midnight + day * 86400u + a->minute_of_day * 60u, &d);
        if (a->weekdays && !(a->weekdays >> d.weekday & 1)) continue;
        if (!zone_to_utc(&d, &t) && t > now) return t;
    }
    return 0;
}

/* ---- the store ---- */

static void store_path(int uid, char *path, const char *suffix)
{
    ksnprintf(path, VPATH_MAX, "%s/%d.db%s", STORE_DIR, uid, suffix);
}

static uint32_t checksum(const struct record *recs, int n)
{
    uint32_t h = 2166136261u;               /* FNV-1a */
    const uint8_t *p = (const uint8_t *)recs;
    for (size_t i = 0; i < (size_t)n * sizeof(*recs); i++) h = (h ^ p[i]) * 16777619u;
    return h;
}

/* Read a user's entries into recs[ALARM_PER_USER]. Returns their number; a missing file is 0 entries, and
 * so is a damaged one (logged). */
static int load(int uid, struct record *recs)
{
    PATH_BUF(path);
    if (!path) return 0;
    struct header h;
    store_path(uid, path, "");
    int fd = vfs_open(path, VO_READ);
    if (fd < 0) return 0;
    int n = vfs_read(fd, &h, sizeof(h));
    if (n == (int)sizeof(h) && !memcmp(h.magic, "C3AL", 4) && h.version != STORE_VERSION) {
        vfs_close(fd);                  /* written by another version of the system: not ours to read */
        return 0;
    }
    bool ok = n == (int)sizeof(h) && !memcmp(h.magic, "C3AL", 4) &&
              h.record_size == sizeof(*recs) && h.count <= ALARM_PER_USER;
    if (ok) ok = vfs_read(fd, recs, (uint32_t)(h.count * sizeof(*recs))) == (int)(h.count * sizeof(*recs)) &&
                 checksum(recs, h.count) == h.sum;
    vfs_close(fd);
    if (!ok) { kprintf("[alarm] %s is damaged, its alarms are lost\n", path); return 0; }
    for (int i = 0; i < h.count; i++) {
        struct alarm *a = &recs[i].a;
        recs[i].app[ALARM_APP_MAX - 1] = a->key[ALARM_KEY_MAX - 1] = 0;
        a->title[ALARM_TITLE_MAX - 1] = a->body[ALARM_BODY_MAX - 1] = 0;
        if (a->reserved == ON_UPTIME && h.boot != boot_id) a->reserved = LOST;
        if (a->reserved == COUNTING && h.boot != boot_id) a->reserved = ON_CLOCK;
    }
    return h.count;
}

static int save(int uid, const struct record *recs, int n)
{
    PATH_BUF(path);
    PATH_BUF(tmp);
    if (!path || !tmp) return ALARM_E_IO;
    struct header h = { { 'C', '3', 'A', 'L' }, STORE_VERSION, (uint16_t)n, sizeof(*recs), boot_id, checksum(recs, n) };
    uint32_t bytes = (uint32_t)((size_t)n * sizeof(*recs));
    store_path(uid, path, "");
    store_path(uid, tmp, ".new");
    vfs_mkdir("/var");
    vfs_mkdir_mode(STORE_DIR, 0700);
    int fd = vfs_create(tmp, VO_WRITE | VO_CREAT | VO_TRUNC, 0600);
    if (fd < 0) return ALARM_E_IO;
    vfs_chmod(tmp, 0600);
    bool ok = vfs_write(fd, &h, sizeof(h)) == (int)sizeof(h) && vfs_write(fd, recs, bytes) == (int)bytes;
    ok = vfs_close(fd) >= 0 && ok;
    /* the rename replaces the old file in one step: a power cut leaves the old or the new one, never half */
    if (ok && vfs_rename(tmp, path) >= 0) return 0;
    vfs_remove(tmp);
    return ALARM_E_IO;
}

/* ---- delivery: the only code that talks to the notification system (and to the sound) ----
 * A click on a notification starts the app with "--alarm <key>", if it is a program: not for a shell command
 * (the alarm command's own entries), and not for a program file that is neither a system app nor a package.
 * "system" is the stored origin, never anything the app said. */

enum { SENT, DROPPED, LATER };          /* what became of a notification: shown; lost for good; try again */

/* The alert entries that ring or are snoozed */
enum { TODO_NONE, TODO_STOP, TODO_SNOOZE };
struct ring {
    bool     used, late;                /* late: its notification is gone and an answer was not seen yet */
    uint32_t id;                        /* its live notification; 0 while it is snoozed or being finished */
    uint32_t due;                       /* second since boot: ringing: it then counts as missed; snoozed: it rings again */
    int      tone;                      /* handle of the alarm tone, 0 = silent */
    uint8_t  stop;                      /* number of the Stop button in its notification */
    uint8_t  todo;                      /* the answer that refresh() has to carry out */
    uint8_t  origin;                    /* with app: whose entry it is */
    char     app[ALARM_APP_MAX], key[ALARM_KEY_MAX];
};
static struct ring rings[NOTIFY_LIVE_MAX];
static uint32_t ring_next;              /* earliest due of them, 0 = none */

/* Answers of the user, written by the display server's task and read by init */
static struct { uint32_t id; uint8_t action; } answers[NOTIFY_LIVE_MAX];
static volatile uint8_t nanswers;

/* on_action of an alert notification. It runs in the display server's task with that server's lock held:
 * note the answer and wake init, nothing else. */
static void answered(uint32_t id, int action, void *ctx)
{
    irq_state_t f = arch_irq_save();
    if (nanswers < NOTIFY_LIVE_MAX) {
        answers[nanswers].id = id;
        answers[nanswers].action = (uint8_t)action;
        nanswers++;
    }
    arch_irq_restore(f);
    init_wake();
}

/* The alarm tone of an entry with ALARM_SOUND. In a build without sound these do nothing. */
static int tone_start(bool loop)
{
#ifdef CONFIG_AUDIO
    int h = audio_alert_start(AUDIO_ALERT_ALARM, loop);
    return h > 0 ? h : 0;
#else
    return 0;
#endif
}

static void tone_stop(struct ring *g)
{
#ifdef CONFIG_AUDIO
    if (g->tone) audio_alert_stop(g->tone);
#endif
    g->tone = 0;
}

static struct ring *ring_find(const char *app, int origin, const char *key)
{
    for (int i = 0; i < NOTIFY_LIVE_MAX; i++)
        if (rings[i].used && rings[i].origin == origin && !strcmp(rings[i].app, app) && !strcmp(rings[i].key, key)) return &rings[i];
    return NULL;
}

/* Forget a ring and take its notification away. An answer that is already on its way finds no ring. */
static void ring_drop(struct ring *g)
{
    if (!g) return;
    tone_stop(g);
    if (g->id) notify_close(g->id);
    g->used = false;
}

static void ring_drop_all(void)
{
    for (int i = 0; i < NOTIFY_LIVE_MAX; i++) if (rings[i].used) ring_drop(&rings[i]);
}

/* Hand the answers to their rings. An answer for an entry that was cancelled or replaced meanwhile is
 * recognised by its notification id, which no ring has any more, and dropped. */
static void take_answers(void)
{
    for (;;) {
        irq_state_t f = arch_irq_save();
        bool any = nanswers > 0;
        uint32_t id = any ? answers[nanswers - 1].id : 0;
        int action = any ? answers[nanswers - 1].action : 0;
        if (any) nanswers--;
        arch_irq_restore(f);
        if (!any) return;
        for (int i = 0; i < NOTIFY_LIVE_MAX; i++) {
            struct ring *g = &rings[i];
            if (!g->used || !g->id || g->id != id) continue;
            tone_stop(g);
            g->id = 0;                  /* the notification is gone already */
            g->todo = action == NOTIFY_ACT_OPEN || action == g->stop ? TODO_STOP : TODO_SNOOZE;
        }
    }
}

/* The strip says what it is about: a countdown ("relative") is a timer, every other entry an alarm, and a
 * missed one an error. */
static uint8_t kind_of(const struct record *r) { return r->a.kind == ALARM_RELATIVE ? NOTIFY_INFO : NOTIFY_WARNING; }

/* An app without the permission to notify, or one the user muted, loses the notification without a word: the
 * entry goes on as if it had been shown (a repeating one waits for its next time, a one-time one is removed). */
static int post(const struct record *r, uint8_t kind, const char *title, const char *body, bool alert, uint32_t *id,
                uint8_t *stop)
{
    static bool complained;
    char args[NOTIFY_ARGS_MAX], snooze[NOTIFY_LABEL_MAX];
    if (!notify_allowed(r->app) || !alarm_may_notify(r->app, r->origin, session_uid)) return DROPPED;
    ksnprintf(args, sizeof(args), "--alarm %s", r->a.key);
    bool system = r->origin == ALARM_FROM_SYSTEM;
    bool program = r->origin == ALARM_FROM_PACKAGE || (system && sysimg_find(r->app));
    struct notify_req q = { .app = r->app, .system = system, .kind = kind, .title = title, .body = body,
                            .open_args = program ? args : NULL };
    if (alert) {
        q.flags = NOTIFY_F_STICKY | NOTIFY_F_ALARM;
        q.on_action = answered;
        ksnprintf(snooze, sizeof(snooze), "Snooze %um", (unsigned)r->a.snooze_min);
        if (r->a.snooze_min) { q.action[0] = snooze; q.action[1] = "Stop"; *stop = 1; }
        else { q.action[0] = "Stop"; *stop = 0; }
    }
    int res = notify_post_ex(&q, id);
    if (res == NOTIFY_OK) return SENT;
    if (res == NOTIFY_FULL) return LATER;       /* no place, or over the rate limit */
    if (res != NOTIFY_MUTED && !complained) {
        complained = true;
        kprintf("[alarm] a notification for %s was refused (%d)\n", r->app, res);
    }
    return DROPPED;
}

static int deliver(const struct record *r)
{
    int res = post(r, kind_of(r), r->a.title, r->a.body, false, NULL, NULL);
    if (res == SENT && (r->a.flags & ALARM_SOUND)) tone_start(false);
    return res;
}

/* "Missed 07:00"; without a time if the entry has none that passed. A missed notice has one line for the
 * user's text: the body that the ringing one shows (a Clock alarm: title "Alarm", body its label), or the
 * title of an entry without a body. */
static int deliver_missed(const struct record *r)
{
    char title[ALARM_TITLE_MAX] = "Missed alarm";
    struct datetime d;
    uint32_t now = time_now();
    if (on_clock(&r->a) && r->a.when && now && r->a.when <= now) {
        zone_to_local(r->a.when, &d);
        ksnprintf(title, sizeof(title), "Missed %02u:%02u", (unsigned)d.hour, (unsigned)d.minute);
    }
    return post(r, NOTIFY_ERROR, title, r->a.body[0] ? r->a.body : r->a.title, false, NULL, NULL);
}

/* An alert entry is due (or its snooze is over): show it and remember it. SENT: it rings now. */
static int ring_start(struct record *r, uint32_t up)
{
    struct ring *g = ring_find(r->app, r->origin, r->a.key);
    uint32_t id = 0;
    uint8_t stop = 0;
    for (int i = 0; !g && i < NOTIFY_LIVE_MAX; i++) if (!rings[i].used) g = &rings[i];
    if (!g) return LATER;
    int res = post(r, kind_of(r), r->a.title, r->a.body, true, &id, &stop);
    if (res != SENT) return res;
    if (!id) return DROPPED;            /* shown nowhere that could answer: handled like an ordinary alarm */
    memset(g, 0, sizeof(*g));
    g->used = true;
    g->id = id;
    g->due = up + ALARM_RING_SECONDS;
    g->stop = stop;
    g->origin = r->origin;
    strlcpy(g->app, r->app, sizeof(g->app));
    strlcpy(g->key, r->a.key, sizeof(g->key));
    if (r->a.flags & ALARM_SOUND) g->tone = tone_start(true);
    r->a.state = ALARM_RINGING;
    return SENT;
}

static void ring_wake_at(uint32_t due)
{
    if (!ring_next || due < ring_next) ring_next = due;
}

/* A record whose state is ringing or snoozed: carry out the user's answer, the ring timeout or the end of
 * the snooze. Returns true if the entry is finished and, being a one-time entry, has to be removed. */
static bool ring_step(struct record *r, uint32_t up, bool repeats, bool *changed)
{
    struct alarm *a = &r->a;
    struct ring *g = ring_find(r->app, r->origin, a->key);
    bool over = false;
    if (!g) {                                           /* a restart or a change of session: nobody answered it */
        if (deliver_missed(r) == LATER) { retry_in(RETRY_S); return false; }
        over = true;
    } else if (g->todo == TODO_STOP) {
        over = true;
    } else if (g->todo == TODO_SNOOZE && !a->snooze_min) {
        over = true;                                    /* it cannot snooze: the answer ends it */
    } else if (g->todo == TODO_SNOOZE) {
        g->todo = TODO_NONE;
        g->id = 0;
        g->due = up + a->snooze_min * 60u;
        a->state = ALARM_SNOOZED;
        *changed = true;
    } else if (g->id && up >= g->due) {                 /* it rang for ALARM_RING_SECONDS */
        if (!notify_close(g->id) && !g->late) {         /* gone already: an answer may be on its way */
            g->late = true;
            g->due = up + ANSWER_S;
        } else {
            tone_stop(g);
            g->id = 0;
            if (deliver_missed(r) == LATER) {           /* without its ring it is reported at the retry */
                g->used = false;
                retry_in(RETRY_S);
                return false;
            }
            over = true;
        }
    } else if (!g->id && a->state == ALARM_SNOOZED && up >= g->due) {
        int res = ring_start(r, up);
        if (res == LATER) retry_in(ALERT_RETRY_S);
        else if (res == DROPPED) over = true;
        else *changed = true;
    }
    if (!over) {
        if (g && g->used && g->due > up) ring_wake_at(g->due);
        return false;
    }
    if (g) { tone_stop(g); g->used = false; }
    a->state = 0;
    *changed = true;
    return !repeats;
}

/* ---- whose entry it is ---- */

/* Without a process layer there is no sandbox either; proc/sys_alarm.c asks it. */
__attribute__((weak)) bool alarm_may_notify(const char *app_id, int origin, int uid) { return true; }

/* Without a process layer every program is part of the kernel image, and so is every app id. With one,
 * proc/sys_alarm.c answers from the system image and /data/apps. */
__attribute__((weak)) int alarm_program_exists(const char *app_id, int origin)
{
    return origin == ALARM_FROM_SYSTEM ? 1 : 0;
}

/* Is the program that owns this record still there, with the same origin? If not, the record must go: an
 * app that was removed, or another program that now has the id, must not get this alarm. One log line per
 * app. Returns 1 (keep), 0 (drop) or -1 (cannot tell now: keep it and do not fire it). */
static int owner_check(const struct record *r)
{
    static char said[ALARM_APP_MAX];
    int there = alarm_program_exists(r->app, r->origin);
    if (there == 0 && strcmp(said, r->app)) {
        strlcpy(said, r->app, sizeof(said));
        kprintf("[alarm] %s is no longer installed (or is another program now): its alarms are dropped\n", r->app);
    }
    return there;
}

/* ---- the table ---- */

static void arm(const struct record *r, uint32_t due)
{
    int at = narmed;
    while (at > 0 && armed[at - 1].due > due) at--;
    if (at == ALARM_ARMED) return;
    if (narmed < ALARM_ARMED) narmed++;
    memmove(&armed[at + 1], &armed[at], (size_t)(narmed - 1 - at) * sizeof(armed[0]));
    strlcpy(armed[at].app, r->app, sizeof(armed[at].app));
    strlcpy(armed[at].key, r->a.key, sizeof(armed[at].key));
    armed[at].due = due;
}

/* Go through the session user's store: carry out answers, fire what is due, report what was missed, bring
 * fire times up to date, and arm the entries that come next. recompute: the clock or the zone changed.
 * verify: check for every entry that its program still exists (a store is taken up: boot, a change of
 * session); otherwise only entries that are due are checked. */
static void refresh(bool recompute, bool verify)
{
    narmed = 0;
    ring_next = 0;
    retry_at = 0;
    take_answers();
    if (session_uid < 0) return;
    struct record *recs = kmalloc(ALARM_PER_USER * sizeof(*recs));
    if (!recs) { retry_in(RETRY_S); return; }
    int n = load(session_uid, recs);
    uint32_t now = time_now(), up = uptime();
    bool changed = false;
    for (int i = 0; i < n; i++) {
        struct record *r = &recs[i];
        struct alarm *a = &r->a;
        bool repeats = a->kind == ALARM_REPEAT && a->weekdays, gone = false;
        int res = -1;                                       /* what became of an entry that is due */
        bool due = a->reserved == LOST || (a->reserved == ON_UPTIME ? a->when <= up : now && a->when && a->when <= now);
        int owner = verify || due ? owner_check(r) : 1;
        if (owner == 0) {                                   /* its program is gone: never shown */
            ring_drop(ring_find(r->app, r->origin, a->key));
            recs[i--] = recs[--n];
            changed = true;
            continue;
        }
        if (owner < 0) { retry_in(RETRY_S); continue; }     /* cannot tell now: neither fired nor armed */
        if (a->state == ALARM_RINGING || a->state == ALARM_SNOOZED) {
            gone = ring_step(r, up, repeats, &changed);
            if (!gone && a->state) continue;                /* still ringing or snoozed: nothing else applies */
        }
        if (!gone && a->reserved == ON_UPTIME && now) {     /* the clock became known: give it a real time */
            a->when = now + (a->when > up ? a->when - up : 0);
            a->reserved = COUNTING;
            changed = true;
        }
        if (gone) {
            /* finished above */
        } else if (a->reserved == LOST) {
            res = deliver_missed(r);
        } else if (a->reserved == ON_UPTIME ? a->when <= up : now && a->when && a->when <= now) {
            if (on_clock(a) && a->when + MISSED_AFTER < now) res = deliver_missed(r);
            else res = a->flags & ALARM_ALERT ? ring_start(r, up) : deliver(r);
        } else if (now && a->kind == ALARM_REPEAT && (recompute || !a->when)) {
            uint64_t t = next_repeat(a, now);
            if (t != a->when) { a->when = t; changed = true; }
        }
        if (res == LATER) {
            retry_in(a->flags & ALARM_ALERT ? ALERT_RETRY_S : RETRY_S);
        } else if (res >= 0) {                              /* shown, or lost for good */
            changed = true;
            if (repeats) a->when = next_repeat(a, now);     /* its schedule goes on while it rings */
            else if (a->state != ALARM_RINGING) gone = true;
        }
        if (gone) {
            recs[i--] = recs[--n];
            changed = true;
            continue;
        }
        if (res == LATER) continue;                         /* retry_at brings it back */
        if (a->state == ALARM_RINGING) {
            const struct ring *g = ring_find(r->app, r->origin, a->key);
            if (g) ring_wake_at(g->due);
        } else if (a->reserved == ON_UPTIME) {
            if (a->when > up) arm(r, (uint32_t)a->when);
        } else if (now && a->when > now) {
            arm(r, up + (uint32_t)(a->when - now));
        }
    }
    if (changed && save(session_uid, recs, n)) kprintf("[alarm] cannot write the alarms of user %d\n", session_uid);
    kfree(recs);
}

uint32_t alarm_poll(void)
{
    uint32_t up = uptime();
    irq_state_t f = arch_irq_save();        /* read and clear as one: a setting in between must not be lost */
    bool recompute = clock_dirty;
    clock_dirty = false;
    arch_irq_restore(f);
    follow_clock();
    if (recompute || nanswers || (retry_at && retry_at <= up) || (narmed && armed[0].due <= up) ||
        (ring_next && ring_next <= up)) {
        refresh(recompute, false);
        up = uptime();
    }
    uint32_t due = narmed ? armed[0].due : 0;
    if (ring_next && (!due || ring_next < due)) due = ring_next;
    if (retry_at && (!due || retry_at < due)) due = retry_at;
    if (!due) return 0;
    uint32_t wait = due > up ? due - up : 1;
    return (wait < WAIT_MAX_S ? wait : WAIT_MAX_S) * 1000u;
}

void alarm_boot(void)
{
    if (random_get(&boot_id, sizeof(boot_id))) boot_id = (uint16_t)platform_time_us();
    if (!boot_id) boot_id = 1;
    session_uid = 0;
    refresh(false, true);
}

/* ---- requests, run by init ---- */

static bool text_ok(const char *s, size_t max)
{
    for (size_t i = 0; i < max; i++) if (!s[i]) return true;
    return false;
}

static bool key_ok(const char *key)
{
    size_t n = 0;
    for (; n < ALARM_KEY_MAX && key[n]; n++)
        if (!((key[n] >= 'a' && key[n] <= 'z') || (key[n] >= '0' && key[n] <= '9') || key[n] == '-')) return false;
    return n > 0 && n < ALARM_KEY_MAX;
}

static bool valid(const struct alarm *a)
{
    if (!key_ok(a->key) || !text_ok(a->title, sizeof(a->title)) || !text_ok(a->body, sizeof(a->body)) || !a->title[0]) return false;
    if ((a->flags & ~(ALARM_ALERT | ALARM_SOUND)) || a->snooze_min > 60 || a->reserved) return false;
    switch (a->kind) {
    case ALARM_WALL:     return a->when >= TIME_MIN_SANE && a->when < TIME_MAX_SANE;
    case ALARM_RELATIVE: return a->when >= 1 && a->when <= 366u * 86400u;
    case ALARM_REPEAT:   return a->minute_of_day < 1440 && a->weekdays < 128;
    }
    return false;
}

/* Is the record one of the app that makes the request in progress? Id and origin both have to match. */
static bool mine(const struct record *r)
{
    return r->origin == stage.origin && !strcmp(r->app, stage.app);
}

static int find(const struct record *recs, int n, const char *key)
{
    for (int i = 0; i < n; i++) if (mine(&recs[i]) && !strcmp(recs[i].a.key, key)) return i;
    return -1;
}

static int do_set(struct record *recs, int n)
{
    uint32_t now = time_now();
    int at = find(recs, n, stage.a.key), own = 0;
    for (int i = 0; i < n; i++) if (mine(&recs[i])) own++;
    if (at < 0 && (own >= ALARM_PER_APP || n >= ALARM_PER_USER)) return ALARM_E_NOSPC;
    if (at < 0) at = n++;
    struct record *r = &recs[at];
    memset(r, 0, sizeof(*r));
    strlcpy(r->app, stage.app, sizeof(r->app));
    r->origin = (uint8_t)stage.origin;
    r->a = stage.a;
    r->a.state = 0;
    if (r->a.kind == ALARM_RELATIVE) {
        r->a.reserved = now ? COUNTING : ON_UPTIME;
        r->a.when += now ? now : uptime();
    } else if (r->a.kind == ALARM_REPEAT) {
        r->a.when = now ? next_repeat(&r->a, now) : 0;
    }
    return save(stage.uid, recs, n);
}

static int do_list(const struct record *recs, int n)
{
    uint32_t now = time_now();
    int count = 0;
    for (int i = 0; i < n && count < ALARM_PER_APP; i++) {
        if (!mine(&recs[i])) continue;
        struct alarm a = recs[i].a;
        bool known = on_clock(&a) && a.when;
        const struct ring *g = stage.uid == session_uid ? ring_find(stage.app, stage.origin, a.key) : NULL;
        if (a.state == ALARM_RINGING || a.state == ALARM_SNOOZED) {
            if (a.state == ALARM_SNOOZED) {                 /* its next time is the end of the snooze */
                known = g && now;
                if (known) a.when = now + (g->due > uptime() ? g->due - uptime() : 0);
            }
        } else {
            a.state = known && !now ? ALARM_NO_CLOCK : on_clock(&a) && !a.when ? ALARM_NO_CLOCK : ALARM_ARMED_ST;
        }
        if (!known) a.when = 0;
        a.reserved = 0;
        int at = count++;                           /* earliest first; entries without a time last */
        while (at > 0 && a.when && (!stage.out[at - 1].when || stage.out[at - 1].when > a.when)) {
            stage.out[at] = stage.out[at - 1];
            at--;
        }
        stage.out[at] = a;
    }
    return count;
}

/* The users that have a store, found by their file names */
#define STORES_MAX 32
static int store_users(int uids[STORES_MAX])
{
    int nuids = 0;
    struct vdirent de;
    uint32_t uid;
    int dir = vfs_opendir(STORE_DIR);
    if (dir < 0) return 0;                                  /* no store at all yet */
    while (nuids < STORES_MAX && vfs_readdir(dir, &de) == 1) {
        size_t len = strlen(de.name);
        if (len < 4 || len > 13 || strcmp(de.name + len - 3, ".db")) continue;     /* not "<uid>.db" */
        de.name[len - 3] = 0;
        if (parse_u32(de.name, &uid)) uids[nuids++] = (int)uid;
    }
    vfs_close(dir);
    return nuids;
}

/* A package was removed: its entries go, in the store of every user. The stores are found by their file
 * names; a user's file is rewritten only if it held such an entry, so a second call changes nothing. */
static int app_removed(void)
{
    int uids[STORES_MAX], nuids = store_users(uids);
    for (int i = 0; i < NOTIFY_LIVE_MAX; i++)               /* nothing of it keeps ringing */
        if (rings[i].used && rings[i].origin == ALARM_FROM_PACKAGE && !strcmp(rings[i].app, stage.app)) ring_drop(&rings[i]);
    struct record *recs = kmalloc(ALARM_PER_USER * sizeof(*recs));
    if (!recs) return ALARM_E_IO;
    for (int u = 0; u < nuids; u++) {
        int n = load(uids[u], recs), kept = 0;
        for (int i = 0; i < n; i++)
            if (recs[i].origin != ALARM_FROM_PACKAGE || strcmp(recs[i].app, stage.app)) recs[kept++] = recs[i];
        if (kept == n) continue;
        if (save(uids[u], recs, kept)) kprintf("[alarm] cannot write the alarms of user %d\n", uids[u]);
        else if (uids[u] == session_uid) refresh(false, false);
    }
    kfree(recs);
    return 0;
}

/* The clock was moved: entries that count elapsed time move with it, in the store of every user. Whole seconds are
 * applied and the rest is kept, so that many small corrections add up. */
static void follow_clock(void)
{
    irq_state_t f = arch_irq_save();
    int64_t seconds = clock_jumped_us / 1000000;
    clock_jumped_us -= seconds * 1000000;
    arch_irq_restore(f);
    if (!seconds) return;
    int uids[STORES_MAX], nuids = store_users(uids);
    struct record *recs = nuids ? kmalloc(ALARM_PER_USER * sizeof(*recs)) : NULL;
    if (!recs) {
        if (nuids) kprintf("[alarm] no memory: countdowns moved with the clock\n");
        return;
    }
    for (int u = 0; u < nuids; u++) {
        int n = load(uids[u], recs);
        bool changed = false;
        for (int i = 0; i < n; i++) {
            struct alarm *a = &recs[i].a;
            if (a->reserved != COUNTING) continue;
            a->when += (uint64_t)seconds;                   /* backwards too: the sum wraps to the difference */
            changed = true;
        }
        if (changed && save(uids[u], recs, n)) kprintf("[alarm] cannot write the alarms of user %d\n", uids[u]);
    }
    kfree(recs);
}

static int run(void)
{
    follow_clock();                         /* an entry set now must not be moved by an earlier jump */
    PATH_BUF(path);
    if (!path) return ALARM_E_IO;
    int r = 0;
    if (stage.op == OP_SESSION_START || stage.op == OP_SESSION_END) {
        ring_drop_all();                    /* of the session that ends: nobody else may answer them */
        session_uid = stage.op == OP_SESSION_START ? stage.uid : 0;    /* signed out: root's, as after boot */
        refresh(false, true);
        return 0;
    }
    if (stage.op == OP_APP_REMOVED) return app_removed();
    if (stage.op == OP_USER_REMOVED) {
        store_path(stage.uid, path, "");
        vfs_remove(path);
        if (stage.uid == session_uid) { ring_drop_all(); refresh(false, false); }
        return 0;
    }
    struct record *recs = kmalloc(ALARM_PER_USER * sizeof(*recs));
    if (!recs) return ALARM_E_IO;
    int n = load(stage.uid, recs), at = find(recs, n, stage.key);
    /* the ring of the entry in question: only the session user's entries ring */
    struct ring *g = stage.uid != session_uid ? NULL
                   : ring_find(stage.app, stage.origin, stage.op == OP_SET ? stage.a.key : stage.key);
    switch (stage.op) {
    case OP_SET:
        r = do_set(recs, n);
        if (r >= 0) ring_drop(g);                           /* the entry it replaced was ringing or snoozed */
        break;
    case OP_LIST:    r = do_list(recs, n); break;
    case OP_DISMISS:                                        /* what the buttons do; refresh() carries it out */
        if (at < 0) r = ALARM_E_NOENT;
        else if (!g || (stage.arg && (!g->id || !recs[at].a.snooze_min))) r = ALARM_E_INVAL;
        else {
            tone_stop(g);
            if (g->id) notify_close(g->id);
            g->id = 0;
            g->todo = stage.arg ? TODO_SNOOZE : TODO_STOP;
        }
        break;
    case OP_CANCEL:
        if (at < 0) { r = ALARM_E_NOENT; break; }
        ring_drop(g);
        recs[at] = recs[n - 1];
        r = save(stage.uid, recs, n - 1);
        break;
    }
    kfree(recs);
    if (r >= 0 && stage.op != OP_LIST && stage.uid == session_uid) refresh(false, false);
    return r;
}

/* ---- the calls ---- */

static int request(int op, const char *app, int origin, int uid, const char *key, const struct alarm *a, int arg,
                   struct alarm *out, int max)
{
    if (app && (!app[0] || strlen(app) >= ALARM_APP_MAX)) return ALARM_E_PERM;
    if (key && !(text_ok(key, ALARM_KEY_MAX) && key_ok(key))) return ALARM_E_INVAL;
    if (a && !valid(a)) return ALARM_E_INVAL;
    init_request_begin();
    stage.op = op;
    stage.uid = uid;
    stage.origin = origin;
    stage.arg = arg;
    strlcpy(stage.app, app ? app : "", sizeof(stage.app));
    strlcpy(stage.key, key ? key : "", sizeof(stage.key));
    if (a) stage.a = *a;
    int r = init_request_run(run);
    for (int i = 0; out && i < r && i < max; i++) out[i] = stage.out[i];
    init_request_end();
    return out && r > max ? max : r;
}

int alarm_set_as(const char *app_id, int origin, int uid, const struct alarm *a)
{
    return request(OP_SET, app_id, origin, uid, NULL, a, 0, NULL, 0);
}

int alarm_cancel_as(const char *app_id, int origin, int uid, const char *key)
{
    return request(OP_CANCEL, app_id, origin, uid, key, NULL, 0, NULL, 0);
}

int alarm_list_as(const char *app_id, int origin, int uid, struct alarm *out, int max)
{
    return max < 0 ? ALARM_E_INVAL : request(OP_LIST, app_id, origin, uid, NULL, NULL, 0, out, max);
}

int alarm_dismiss_as(const char *app_id, int origin, int uid, const char *key, int snooze)
{
    return request(OP_DISMISS, app_id, origin, uid, key, NULL, snooze, NULL, 0);
}

/* Kernel code and shell commands act as system programs */
int alarm_set(const char *app_id, int uid, const struct alarm *a)      { return alarm_set_as(app_id, ALARM_FROM_SYSTEM, uid, a); }
int alarm_cancel(const char *app_id, int uid, const char *key)         { return alarm_cancel_as(app_id, ALARM_FROM_SYSTEM, uid, key); }
int alarm_list(const char *app_id, int uid, struct alarm *out, int max) { return alarm_list_as(app_id, ALARM_FROM_SYSTEM, uid, out, max); }
int alarm_dismiss(const char *app_id, int uid, const char *key, int snooze)
{
    return alarm_dismiss_as(app_id, ALARM_FROM_SYSTEM, uid, key, snooze);
}

void alarm_session_start(int uid) { request(OP_SESSION_START, NULL, 0, uid, NULL, NULL, 0, NULL, 0); }
void alarm_session_end(int uid)   { request(OP_SESSION_END, NULL, 0, uid, NULL, NULL, 0, NULL, 0); }
void alarm_user_removed(int uid)  { request(OP_USER_REMOVED, NULL, 0, uid, NULL, NULL, 0, NULL, 0); }
void alarm_app_removed(const char *app_id) { request(OP_APP_REMOVED, app_id, ALARM_FROM_PACKAGE, 0, NULL, NULL, 0, NULL, 0); }

void alarm_clock_changed(int64_t jumped_us)
{
    irq_state_t f = arch_irq_save();
    clock_jumped_us += jumped_us;
    clock_dirty = true;
    arch_irq_restore(f);
    init_wake();
}

/* The app that calls: the name of its task, as for notifications (a thread counts as its app) */
static const char *caller(void)
{
    return (current_task->app ? &tasks[current_task->app] : current_task)->name;
}

int alarm_app_set(const struct alarm *a)                { return alarm_set(caller(), current_task->uid, a); }
int alarm_app_cancel(const char *key)                   { return alarm_cancel(caller(), current_task->uid, key); }
int alarm_app_list(struct alarm *out, int max)          { return alarm_list(caller(), current_task->uid, out, max); }
int alarm_app_dismiss(const char *key, int snooze)      { return alarm_dismiss(caller(), current_task->uid, key, snooze); }
