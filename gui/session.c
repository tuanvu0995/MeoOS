/* The graphical session: login screen, lock screen and log out (include/session.h, docs/ui/login-lock.md).
 *
 * This is part of the display server, not an app: while nobody is signed in or the session is locked,
 * compositor.c draws nothing but session_draw() and hands every key and click to this file, so there is
 * no window that could be covered, killed or spied on. Passwords are checked against /etc/shadow by
 * kernel/users.c, in the "session" task, so the pointer keeps moving while the hash is computed. */
#include "winlayers.h"
#include "gui_session.h"
#include "privsign.h"
#include "handoff_server.h"
#include "filepick_server.h"
#include "keyask_server.h"
#include "win.h"
#include "users.h"
#include "vfs.h"
#include "pathbuf.h"
#include "settings.h"
#include "uitheme.h"
#include "sha256.h"
#include "monocypher.h"     /* crypto_wipe(): zeroing that the compiler may not drop */
#include "notify.h"
#include "clipboard.h"
#include "proc.h"
#include "inputmethod.h"
#include "avatar.h"
#include "notify.h"
#include "icons.h"
#include "media_gui.h"
#include "disks.h"          /* system_live() */
#include <string.h>

#define PW_MAX      (USER_PASSWORD_MAX + 1)
#define MAX_USERS   8
#define CLOSE_MS    1500        /* how long apps get to close their windows at log out */
#define KILL_MS     1000        /* how long a task that had to be ended gets to leave a kernel lock */
#define AUTOSTART_MAX  8        /* programs in the setting session.autostart */
#define AUTOSTART_NAME 24       /* bytes of one name, with its terminating 0 */
#define LOGIN_ITEMS_FILE ".login-items"     /* in the home folder: written by apps (rust/c3apps/src/loginitems/) */
#define LOGIN_ITEMS_MAX  8      /* apps in that file */
#define LOGIN_ITEMS_SIZE 512    /* bytes of that file; a longer one is ignored */

enum { JOB_AUTH = 1, JOB_LOGOUT = 2, JOB_USERS = 4, JOB_ADMIN = 8, JOB_SETUP = 16, JOB_AUTOLOGIN = 32,
       JOB_DESKTOP = 64 };

/* The desktop is started again when it ends, at most DESKTOP_RESTARTS times within DESKTOP_WINDOW_MS */
#define DESKTOP_RESTARTS   3
#define DESKTOP_WINDOW_MS  60000u
enum { HIT_NONE, HIT_GO, HIT_PREV, HIT_NEXT, HIT_POWER, HIT_RESTART, HIT_OFF, HIT_ALARM0, HIT_ALARM1 };

/* Everything below is guarded by the display server's lock (gui_lock) */
static int state = SESSION_NONE;
static uint32_t lock_count;             /* goes up by one with every lock (session_lock_count) */
static uint32_t epoch;                  /* changes with every state change: outdated password checks are dropped */
static uint32_t signins;                /* number of the current sign-in (a lock and unlock keep it), from 1 */
static struct user who;                 /* the signed-in user (state != SESSION_NONE) */
static bool who_has_pw;
static struct user cand[MAX_USERS];     /* accounts that can sign in */
static bool cand_has_pw[MAX_USERS];
static int ncand, sel;
static int cand_pic[MAX_USERS], who_pic;     /* their pictures (include/avatar.h), 0 = the initial */
static uint32_t *cand_img[MAX_USERS], *who_img;  /* the pixels of an AVATAR_OWN one, or NULL */
static bool setup;                      /* no account yet: the first-start screen is shown (setup.c) */
static char pw[PW_MAX];                 /* the password being typed (UTF-8); wiped as soon as it is handed over */
static int pwlen;
static bool busy, leaving;              /* a check or a log out is running: input waits */
static uint32_t auth_epoch;
static char note[48];
static int hot;                         /* HIT_* under the pointer */
/* The ringing alarm the lock screen shows (the oldest one; id 0 = none), when it appeared (ticks) and the one
 * under the pressed button */
static struct notify_alarm alarm_now;
static uint32_t alarm_since, alarm_pressed;
#define ALARM_ARM_MS   500      /* a press this soon after the buttons appear was meant for what was there before */
#define ALARM_GAP      12       /* from the alarm's title to its buttons */
#define ALARM_BTN_W    72       /* the least width of the last button (Stop) */

static int alarm_buttons(void) { return alarm_now.action[1][0] ? 2 : alarm_now.action[0][0] ? 1 : 0; }

/* Read the ringing alarms again; true when what the screen shows of them changed. Call with the lock held. */
static bool read_alarm(void)
{
    static struct notify_alarm list[NOTIFY_LIVE_MAX];
    static struct notify_alarm none;
    memset(list, 0, sizeof(list));
    const struct notify_alarm *a = state == SESSION_LOCKED && notify_alarms(list, NOTIFY_LIVE_MAX) > 0 ? &list[0] : &none;
    if (!memcmp(a, &alarm_now, sizeof(alarm_now))) return false;
    if (a->id != alarm_now.id) alarm_since = ticks;
    alarm_now = *a;
    return true;
}
static int pressed;                     /* HIT_* the left button went down on: it acts when released there */
static bool menu_open;                  /* the menu of the power cell (login and first-start screens) */
static uint32_t users_read_at;
static uint32_t launched[MAX_TASKS];    /* serial of each task started for this session (0 = none) */
static int jobs;
static sem_t work;

static void pw_clear(void)
{
    crypto_wipe(pw, sizeof(pw));
    pwlen = 0;
}

/* ---- listeners ---- */
static struct { session_listener fn; void *arg; int owner; uint32_t serial; } listeners[SESSION_LISTENERS];

extern char _text_start[], _text_end[];

static bool have_listeners(void)
{
    bool any = false;
    gui_lock();                                 /* another core may be subscribing */
    for (int i = 0; i < SESSION_LISTENERS && !any; i++)
        any = listeners[i].fn && task_alive(listeners[i].owner, listeners[i].serial);
    gui_unlock();
    return any;
}

/* The key handed to listeners in place of the password: bound to the user and to this purpose */
static void derive(const char *user, const char *password, uint8_t out[SESSION_KEY_LEN])
{
    uint8_t salt[20 + USER_NAME_MAX] = "c3os.session-key.v1";      /* the label, its 0 byte, then the name */
    size_t n = strlen(user);
    memcpy(salt + 20, user, n);
    pbkdf2_sha256(password, salt, 20 + n, SESSION_KEY_ITER, out);
}

int session_subscribe(session_listener fn, void *arg)
{
    struct task *me = current_task->app ? &tasks[current_task->app] : current_task;
    int r = -1;
    /* Listeners receive keys: only code that ships in the read-only system image may be one, not code
     * loaded later into writable memory (installed packages). */
    if ((char *)(uintptr_t)fn < _text_start || (char *)(uintptr_t)fn >= _text_end) return -1;
    gui_lock();
    for (int i = 0; i < SESSION_LISTENERS && r; i++) {
        if (listeners[i].fn && task_alive(listeners[i].owner, listeners[i].serial)) continue;
        listeners[i].fn = fn; listeners[i].arg = arg; listeners[i].owner = me->id; listeners[i].serial = me->serial;
        r = 0;
    }
    gui_unlock();
    return r;
}

void session_unsubscribe(session_listener fn, void *arg)
{
    gui_lock();
    for (int i = 0; i < SESSION_LISTENERS; i++)
        if (listeners[i].fn == fn && listeners[i].arg == arg) listeners[i].fn = NULL;
    gui_unlock();
}

/* Call with the lock held */
static void notify_ev(const struct session_event *ev)
{
    for (int i = 0; i < SESSION_LISTENERS; i++) {
        if (!listeners[i].fn) continue;
        if (!task_alive(listeners[i].owner, listeners[i].serial)) { listeners[i].fn = NULL; continue; }
        listeners[i].fn(ev, listeners[i].arg);
    }
}

static void notify(int event, const uint8_t *key)
{
    notify_ev(&(struct session_event){ .type = event, .uid = who.uid, .key = key });
}

/* What code outside may ask at any moment, also with interrupts masked (the sandbox does): each is one
 * plain read of a value that publish() keeps in step with the state. State and lock count travel in one
 * word so that they are always read as a pair. */
static volatile uint64_t published;             /* lock_count << 8 | state */
static volatile int published_uid = -1;         /* uid of the signed-in user, or -1 */

/* Call with the lock held, after every change of state, who or lock_count */
static void publish(void)
{
    published_uid = state == SESSION_NONE ? -1 : (int)who.uid;
    published = (uint64_t)lock_count << 8 | (unsigned)state;
}

int session_state(void)
{
#ifdef INPUT_INJECT_TEST        /* the test image can pretend to be locked or signed out, keeping the desktop */
    if (win_test_session != SESSION_ACTIVE) return win_test_session;
#endif
    return (int)(published & 0xFF);
}
uint32_t session_lock_count(void)   { return (uint32_t)(published >> 8); }
uint64_t session_state_locks(void)  { return published; }
int session_uid(void)               { return published_uid; }
bool session_shield(void) { return state != SESSION_ACTIVE; }

int session_user(struct user *out)
{
    gui_lock();
    int r = state == SESSION_NONE ? -1 : 0;
    if (!r) *out = who;
    gui_unlock();
    return r;
}

static const char *target_name(void)
{
    if (state == SESSION_LOCKED) return who.name;
    return ncand ? cand[sel].name : "";
}

static bool target_has_pw(void)
{
    if (state == SESSION_LOCKED) return who_has_pw;
    return ncand ? cand_has_pw[sel] : false;
}

/* Seconds before the account on the screen may try again (the wait is kept by kernel/users.c) */
static int screen_wait(void)
{
    return user_verify_wait(target_name(), USER_VERIFY_SCREEN);
}

/* ---- accounts ---- */

/* Accounts that may sign in on the screen: ordinary users whose account is not locked. Never root: the desktop
 * runs as an ordinary user, root is for the serial console and ssh. */
/* The stored pixels of an account's own picture, to be kfree()d; NULL when it has another one or they cannot be
 * had. Reads a file: call without the lock. */
static uint32_t *own_picture(const char *name, int id)
{
    uint32_t *px = id == AVATAR_OWN ? kmalloc(AVATAR_OWN_BYTES) : NULL;
    if (px && user_picture_image(name, px)) { kfree(px); px = NULL; }
    return px;
}

static void read_users(void)
{
    struct user list[MAX_USERS], u;
    bool has[MAX_USERS];
    int pic[MAX_USERS];
    uint32_t *img[MAX_USERS] = { NULL };
    char last[USER_NAME_MAX] = "", cur[USER_NAME_MAX];
    int n = 0;
    for (int i = 0; n < MAX_USERS && !user_at(i, &u); i++) {
        if (u.uid < 1000) continue;
        int st = user_password_state(u.name);
        if (st != PW_OK && st != PW_EMPTY) continue;
        list[n] = u;
        pic[n] = user_picture(u.name);
        img[n] = own_picture(u.name, pic[n]);
        has[n++] = st == PW_OK;
    }
    setting_get_str("session.last_user", last, sizeof(last));
    /* a disk that is not used hides the accounts: that is not a first start, and an account made now would be lost */
    bool first = !vfs_disk_problem() && user_setup_needed();
    if (first) setup_look();
    /* the account files are read without the display server's lock (kernel/users.c, lock order) */
    struct user me;
    bool me_has_pw = !session_user(&me) && user_password_state(me.name) == PW_OK;
    int me_pic = session_uid() < 0 ? 0 : user_picture(me.name);
    uint32_t *me_img = own_picture(me.name, me_pic);
    gui_lock();
    strlcpy(cur, users_read_at && ncand ? cand[sel].name : last, sizeof(cur));
    memcpy(cand, list, sizeof(cand));
    memcpy(cand_has_pw, has, sizeof(cand_has_pw));
    memcpy(cand_pic, pic, sizeof(cand_pic));
    for (int i = 0; i < MAX_USERS; i++) {           /* drawn under the lock: nobody holds the old ones now */
        kfree(cand_img[i]);
        cand_img[i] = img[i];
    }
    ncand = n;
    sel = 0;
    if (setup != first) setup_reset();
    setup = first;
    for (int i = 0; i < n; i++) if (!strcmp(cand[i].name, cur)) sel = i;
    users_read_at = ticks | 1;
    if (state == SESSION_LOCKED && !strcmp(who.name, me.name)) {
        who_has_pw = me_has_pw;
        who_pic = me_pic;
        uint32_t *old = who_img;
        who_img = me_img;
        me_img = old;
    }
    kfree(me_img);
    gui_redraw();
    gui_unlock();
}

/* ---- starting and ending a session ---- */

/* Is the sign-in with this number still the session? Call with the lock held. */
static bool same_signin(uint32_t signin) { return state != SESSION_NONE && signins == signin; }

static bool signin_current(uint32_t signin)
{
    gui_lock();
    bool same = same_signin(signin);
    gui_unlock();
    return same;
}

/* session_spawn(), and with a signin other than 0: only for that sign-in. The user is taken in the same step
 * as the check, and a program whose sign-in ended while it was being started is ended at once (the log out
 * may already have swept the session's tasks, and another user may be signed in by now). */
static int spawn(const char *line, const char *name, bool as_user, uint32_t *serial, uint32_t signin)
{
    struct task *me = current_task;
    uint16_t uid = me->uid, gid = me->gid;
    PATH_BUF(cwd);
    if (!cwd) return -1;
    struct vstat st;
    gui_lock();
    bool in = signin ? same_signin(signin) : state != SESSION_NONE;
    struct user u = who;
    gui_unlock();
    if (as_user && !in) return -1;              /* the session ended meanwhile: never run it as the caller (root) */
    if (as_user) {                              /* the new task inherits the user and the folder of its creator */
        strlcpy(cwd, me->cwd, VPATH_MAX);
        me->uid = u.uid;
        me->gid = u.gid;
        strlcpy(me->cwd, !vfs_stat(u.home, &st) && st.type == VT_DIR ? u.home : "/", sizeof(me->cwd));
    }
    uint32_t started = 0;
    int pid = shell_spawn_serial(line, &console_tty, name, &started);
    if (as_user) {
        me->uid = uid;
        me->gid = gid;
        strlcpy(me->cwd, cwd, sizeof(me->cwd));
    }
    if (pid > 0 && pid < MAX_TASKS && in) {
        gui_lock();
        if (!signin || same_signin(signin)) launched[pid] = started;
        else {
            task_kill_serial(pid, started);
            pid = -1;
        }
        gui_unlock();
    }
    if (serial) *serial = started;
    return pid;
}

int session_spawn(const char *line, const char *name, bool as_user, uint32_t *serial)
{
    return spawn(line, name, as_user, serial, 0);
}

/* Call with the lock held. key: derived from the password that was typed, or NULL. */
/* ---- the idle lock ---- */
static uint32_t input_at;               /* ms: the last input of a person, or the sign-in or unlock */

static uint32_t now_ms(void) { return (uint32_t)(platform_time_us() / 1000); }

/* How long a minute of session.idle_lock_min is. Weak: the test build shortens it. */
__attribute__((weak)) uint32_t session_idle_unit_ms(void) { return 60000; }

void session_input_seen(void) { input_at = now_ms(); }

/* Once a second while the desktop shows, with the lock held. An app that holds the screen awake counts as
 * input: the whole time runs again after it lets go. */
void session_idle_tick(void)
{
    if (state != SESSION_ACTIVE) return;
    if (gui_idle_inhibited()) { input_at = now_ms(); return; }
    int min = setting_get_int("session.idle_lock_min", 10);
    if (min > 0 && now_ms() - input_at >= (uint32_t)min * session_idle_unit_ms()) session_lock();
}

int session_idle_inhibit(int win, bool on)
{
    int me = current_task->app ? current_task->app : current_task->id;
    gui_lock();
    int r = gui_idle_inhibit(win, on, me);
    gui_unlock();
    return r;
}

static void enter(const struct user *u, bool has_pw, const uint8_t *key)
{
    who = *u;
    who_has_pw = has_pw;
    who_pic = 0;                                /* read_users() brings it before the first lock */
    state = SESSION_ACTIVE;
    session_input_seen();
    publish();
    admin_session_changed();
    handoff_session_changed();
    filepick_cancel_all();
    keyask_cancel_all();
    epoch++;
    signins++;
    note[0] = 0;
    pw_clear();
    memset(launched, 0, sizeof(launched));
    gui_shield_changed(false);
    notify(SESSION_EV_LOGIN, key);
}

/* A missing home folder (or one of its usual folders, user_home_ensure()) is created at sign-in; never a reason
 * to refuse the sign-in (the disk may be read-only or full). */
static void prepare_home(const struct user *u)
{
    int bad = user_home_ensure(u);
    if (bad) kprintf("[session] home folders of %s are incomplete (mask %d)\n", u->name, bad);
}

/* A program the session may start by itself: a program of the read-only system image (/system/apps), called
 * by its plain name. Not a shell command, not an installed package, and nothing with a path, an argument or
 * a character the shell gives a meaning to. Decides what sign-in and a click in the notification
 * history may start by name. */
bool session_system_app(const char *name)
{
    size_t n = strlen(name);
    if (!n || n >= AUTOSTART_NAME) return false;
    for (const char *p = name; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '-' || *p == '_')) return false;
    return sysimg_find(name) && !shell_find_cmd(name);      /* the shell would run a command of that name instead */
}

/* The desktop (docs/ui/desktop.md) belongs to every graphical session: it is not in session.autostart, which a
 * user may edit. A build without it has no program of that name. */
static void start_desktop(void)
{
    if (sysimg_find("desktop") && session_spawn("desktop", "desktop", true, NULL) < 0)
        kprintf("[session] the desktop could not be started\n");
}

/* Run by the session task after the desktop's window went away while somebody is signed in. */
static void restart_desktop(void)
{
    static uint32_t first_ms;
    static int count;
    uint32_t now = millis();
    if (!count || now - first_ms > DESKTOP_WINDOW_MS) { first_ms = now; count = 0; }
    if (++count > DESKTOP_RESTARTS) { kprintf("[session] the desktop keeps ending: not started again\n"); return; }
    gui_lock();
    bool in = state != SESSION_NONE;
    gui_unlock();
    if (in) start_desktop();
}

/* TextEdit became the Editor. A session.autostart setting or a login items file written before then still
 * names the old program, so names read from either go through here (desktop shortcuts have the same mapping
 * in rust/c3apps/src/desktop/shortcut.rs). */
static const char *current_name(const char *name) { return !strcmp(name, "textedit") ? "editor" : name; }

/* The "Apps" window is gone (the Start menu lists the apps). It was the default of session.autostart, so a data
 * disk may still name it: that entry is passed over in silence. */
static bool removed_app(const char *name) { return !strcmp(name, "launcher"); }

/* Start the programs named in the setting session.autostart: up to AUTOSTART_MAX names separated by
 * commas. The setting can be written by whoever may change settings, so it is not trusted: an entry that
 * session_system_app() does not accept is skipped and logged (by its position: its text is not ours to print),
 * and the sign-in goes on. Each program is started by name alone, as the user, without a shell. Stops when the
 * sign-in it belongs to has ended. */
static void autostart(uint32_t signin)
{
    start_desktop();
    char list[64];                              /* a string setting holds 47 bytes */
    if (setting_get_str("session.autostart", list, sizeof(list)) <= 0) return;
    int n = 0;
    for (char *p = list, *e; p && *p; p = e) {
        e = strchr(p, ',');
        if (e) *e++ = 0;
        if (++n > AUTOSTART_MAX) { kprintf("[session] autostart: more than %d entries, the rest is skipped\n", AUTOSTART_MAX); break; }
        const char *app = current_name(p);
        if (removed_app(app)) continue;
        if (!session_system_app(app)) kprintf("[session] autostart: entry %d skipped (not an app of the system)\n", n);
        else if (spawn(app, app, true, NULL, signin) < 0) {
            if (!signin_current(signin)) break;
            kprintf("[session] autostart: entry %d could not be started\n", n);
        }
    }
}

/* Is this name an entry of session.autostart, which autostart() has then already started? */
static bool in_autostart(const char *name)
{
    char list[64];                              /* a string setting holds 47 bytes */
    if (setting_get_str("session.autostart", list, sizeof(list)) <= 0) return false;
    int n = 0;
    for (char *p = list, *e; p && *p && n < AUTOSTART_MAX; p = e, n++) {
        e = strchr(p, ',');
        if (e) *e++ = 0;
        if (!strcmp(current_name(p), name)) return true;
    }
    return false;
}

/* Start the apps the signed-in user's LOGIN_ITEMS_FILE names, one per line, each as "<name> --restore": an app
 * adds itself there to come back after the next sign-in. The file is the user's to write, so it is not
 * trusted: it must be a plain file of that user (there are no symbolic links), not too long, and every name
 * passes session_system_app(). Anything else is skipped and logged. Runs after autostart(), never on unlock. What
 * autostart() started is not started a second time: two copies of a single-instance app end each other.
 * The names are one user's, so it stops when the sign-in it belongs to has ended. */
static void login_items(uint32_t signin)
{
    gui_lock();
    bool in = same_signin(signin);
    struct user u = who;
    gui_unlock();
    if (!in) return;
    char path[sizeof(u.home) + sizeof(LOGIN_ITEMS_FILE) + 1], list[LOGIN_ITEMS_SIZE + 1];
    ksnprintf(path, sizeof(path), "%s/%s", u.home, LOGIN_ITEMS_FILE);
    int fd = vfs_open(path, VO_READ);
    if (fd < 0) return;                         /* most users have none */
    struct vstat st;
    bool ok = !vfs_fstat(fd, &st) && st.type == VT_FILE && st.uid == u.uid && st.size <= LOGIN_ITEMS_SIZE;
    int len = ok ? vfs_read(fd, list, LOGIN_ITEMS_SIZE) : -1;
    vfs_close(fd);
    if (len < 0) { kprintf("[session] login items: file ignored (not a readable file of the user, or too long)\n"); return; }
    list[len] = 0;
    const char *seen[LOGIN_ITEMS_MAX];
    int n = 0, count = 0;
    for (char *p = list, *e; *p; p = e) {
        e = strchr(p, '\n');
        if (e) *e++ = 0; else e = p + strlen(p);
        if (!*p) continue;
        ++n;
        const char *app = current_name(p);
        if (removed_app(app)) continue;
        if (!session_system_app(app)) { kprintf("[session] login items: entry %d skipped (not an app of the system)\n", n); continue; }
        int i = 0;
        while (i < count && strcmp(seen[i], app)) i++;
        if (i < count || in_autostart(app)) continue;     /* named twice: started once */
        if (count == LOGIN_ITEMS_MAX) { kprintf("[session] login items: more than %d entries, the rest is skipped\n", LOGIN_ITEMS_MAX); break; }
        seen[count++] = app;
        char line[AUTOSTART_NAME + sizeof(" --restore")];
        ksnprintf(line, sizeof(line), "%s --restore", app);
        if (spawn(line, app, true, NULL, signin) < 0) {
            if (!signin_current(signin)) break;
            kprintf("[session] login items: entry %d could not be started\n", n);
        }
    }
}

/* The check, the count of wrong attempts and the wait are user_verify_password()'s (kernel/users.c); the
 * login and lock screens use the same call with their own source, in do_auth(). */
int session_verify(const char *user, const char *password, int *wait_s)
{
    return user_verify_password(user, password, USER_VERIFY_OTHER, wait_s);
}

int session_change_password(const char *user, const char *old_password, const char *new_password, int *wait_s)
{
    switch (user_change_own_password(user, old_password, new_password, wait_s)) {
    case 0:        return SESSION_PW_OK;
    case UE_AUTH:  return SESSION_PW_WRONG;
    case UE_WAIT:  return SESSION_PW_WAIT;
    case VE_INVAL: return SESSION_PW_INVALID;
    case VE_ACCES:
    case VE_NOENT: return SESSION_PW_REFUSED;
    default:       return SESSION_PW_FAILED;
    }
}

/* kernel/users.c calls this after a password was changed: tell the listeners, with derived keys only */
static void password_changed(const char *name, const char *old_pw, const char *new_pw)
{
    struct user u;
    uint8_t k_new[SESSION_KEY_LEN], k_old[SESSION_KEY_LEN];
    if (!have_listeners() || user_by_name(name, &u)) return;
    if (new_pw[0]) derive(name, new_pw, k_new);
    if (old_pw && old_pw[0]) derive(name, old_pw, k_old);
    gui_lock();
    keyask_forget(u.uid);                       /* a vault held open was opened with the old password */
    notify_ev(&(struct session_event){ .type = SESSION_EV_PASSWORD, .uid = u.uid, .key = new_pw[0] ? k_new : NULL,
                                       .old_key = old_pw && old_pw[0] ? k_old : NULL });
    gui_unlock();
    crypto_wipe(k_new, sizeof(k_new));
    crypto_wipe(k_old, sizeof(k_old));
}

/* kernel/users.c calls this after an account was removed */
static void user_removed(const struct user *u, bool delete_secrets)
{
    gui_lock();
    notify_ev(&(struct session_event){ .type = SESSION_EV_USER_REMOVED, .uid = u->uid, .name = u->name,
                                       .delete_secrets = delete_secrets });
    gui_unlock();
    svc_user_removed(u->uid);
}

static void began_at_screen(const struct user *u, uint32_t signin);

static void do_auth(void)
{
    char name[USER_NAME_MAX], p[PW_MAX];
    struct user u;
    gui_lock();
    uint32_t ep = auth_epoch;
    strlcpy(name, target_name(), sizeof(name));
    memcpy(p, pw, sizeof(p));
    pw_clear();
    gui_unlock();

    /* An account without a password is let in here, at the screen, and nowhere else. Every other one goes
     * through the common check, which also counts a wrong attempt and starts the wait. */
    int st = user_password_state(name);
    bool ok = st == PW_EMPTY || user_verify_password(name, p, USER_VERIFY_SCREEN, NULL) == USER_VERIFY_OK;
    if (ok && user_by_name(name, &u)) ok = false;
    /* listeners (a key vault) get a key derived from the password, never the password; an account
     * without a password has nothing to derive one from, so its sign-in carries no key */
    uint8_t keybuf[SESSION_KEY_LEN], *key = NULL;
    if (ok && st == PW_OK && have_listeners()) { derive(name, p, keybuf); key = keybuf; }
    crypto_wipe(p, sizeof(p));

    /* the hint given at the first start (gui/setup.c), shown in place of "Wrong password" */
    char hint[48] = "Wrong password", key_name[SETTINGS_KEY_MAX], text[32];
    ksnprintf(key_name, sizeof(key_name), "user.hint.%s", name);
    if (!ok && st == PW_OK && setting_get_str(key_name, text, sizeof(text)) > 0) ksnprintf(hint, sizeof(hint), "Hint: %s", text);

    bool start = false;
    uint32_t signin = 0;
    gui_lock();
    if (ep == epoch) {
        if (ok && state == SESSION_NONE) { enter(&u, st == PW_OK, key); start = true; signin = signins; }
        else if (ok && u.uid == who.uid) {      /* unlock: the same account, not a new one of its name */
            state = SESSION_ACTIVE;
            session_input_seen();
            publish();
            epoch++;
            note[0] = 0;
            gui_shield_changed(false);
            gui_session_event(SESSION_ACTIVE);
            notify(SESSION_EV_UNLOCK, key);
        } else {
            strlcpy(note, st == PW_OK ? hint : "This account cannot sign in", sizeof(note));
        }
    }
    if (!leaving) busy = false;                 /* a log out that started meanwhile keeps the screen busy */
    gui_redraw();
    gui_unlock();
    crypto_wipe(keybuf, sizeof(keybuf));
    if (start) began_at_screen(&u, signin);
}

static bool session_tasks_left(void)
{
    for (int i = 1; i < MAX_TASKS; i++)
        if (launched[i] && task_alive(i, launched[i])) return true;
    return gui_window_count() > 0;
}

/* Wait, at most ms, until the session's tasks and windows are gone. Call without the lock. */
static void wait_gone(int ms)
{
    for (int waited = 0; waited < ms; waited += 50) {
        task_sleep(50);
        gui_lock();
        bool left = session_tasks_left();
        gui_unlock();
        if (!left) break;
    }
}

static void do_logout(void)
{
    gui_lock();
    int uid = who.uid;                          /* still the user who is leaving: nobody can sign in while busy */
    gui_unlock();
    svc_session_end(uid);                       /* per-user services stop first, while the session's tasks still run */
    gui_lock();
    gui_close_all();                            /* apps end themselves: files are closed, settings saved */
    gui_unlock();
    wait_gone(CLOSE_MS);
    /* Whatever did not close in time is ended through task_kill(), which has the last word: it refuses
     * essential system tasks (they are not part of the session and keep running) and postpones the end of
     * a task that is inside a kernel lock until it leaves it. So wait once more, briefly, before the
     * clipboard is wiped and the next user may sign in. */
    gui_lock();
    gui_kill_owners();
    for (int i = 1; i < MAX_TASKS; i++)
        if (launched[i] && i != current_task->id && task_alive(i, launched[i]) && task_kill_serial(i, launched[i])) launched[i] = 0;
    /* and every other process that runs as the user, with or without a window, whoever started it. Not for
     * root: the system's own processes run as root and cannot be told from the session's. */
    for (int i = 1; uid && i < MAX_TASKS; i++) {
        struct task *t = &tasks[i];
        uint32_t serial = t->serial;            /* read first: on several cores the slot can change hands meanwhile */
        if (t->proc && t->uid == uid && t->state != T_FREE && t->state != T_ZOMBIE && !task_kill_serial(i, serial)) launched[i] = serial;
    }
    gui_unlock();
    wait_gone(KILL_MS);
    gui_lock();
    memset(launched, 0, sizeof(launched));
    clip_wipe_secret();                         /* zeroes a secret item; the rest goes with the whole clipboard */
    gui_clip_clear();
    notify_session_end();                       /* the next user must not read or answer this one's notifications */
    users_read_at = 0;                          /* select the user who just left */
    gui_unlock();
    read_users();
    gui_lock();
    busy = leaving = false;
    gui_redraw();
    gui_unlock();
}

/* The first account was asked for on the first-start screen: create it and sign it in */
static void do_setup(void)
{
    struct user u;
    char p[PW_MAX];
    if (!setup_job(&u, p)) return;
    uint8_t keybuf[SESSION_KEY_LEN], *key = NULL;
    if (have_listeners()) { derive(u.name, p, keybuf); key = keybuf; }
    crypto_wipe(p, sizeof(p));
    bool start = false;
    uint32_t signin = 0;
    gui_lock();
    setup = false;
    if (state == SESSION_NONE && !busy) { enter(&u, true, key); start = true; signin = signins; }
    gui_unlock();
    crypto_wipe(keybuf, sizeof(keybuf));
    if (start) began_at_screen(&u, signin);
    else read_users();
}

/* The account was signed in at the screen (not unlocked): its record, the next preselection, its home, the
 * services and programs of its session. Call without the lock. */
static void began_at_screen(const struct user *u, uint32_t signin)
{
    user_record_login(u->name, time_now());
    setting_set_str("session.last_user", u->name);
    prepare_home(u);
    svc_session_start(u->uid);
    autostart(signin);
    login_items(signin);
}

/* Once after boot: the account chosen for automatic login, without a password and so without a key for the
 * listeners (nothing that needs the password opens by itself). A later log out shows the login screen. */
static void do_autologin(void)
{
    struct user u;
    if (user_autologin(&u)) return;
    /* the session task may run before the display server has finished starting: wait for it, or the desktop
     * started for the account finds no display and the screen stays at the login (at most 10 s) */
    for (int i = 0; i < 1000 && !win_available(); i++) task_sleep(10);
    bool has_pw = user_password_state(u.name) == PW_OK, start = false;
    uint32_t signin = 0;
    gui_lock();
    if (state == SESSION_NONE && !busy && !setup) { enter(&u, has_pw, NULL); start = true; signin = signins; }
    gui_unlock();
    if (start) began_at_screen(&u, signin);
}

static void session_task(void *arg)
{
    for (;;) {
        sem_wait(&work);
        gui_lock();
        int j = jobs;
        jobs = 0;
        gui_unlock();
        if (j & JOB_LOGOUT) do_logout();
        if (j & JOB_AUTH) do_auth();
        if (j & JOB_ADMIN) admin_job();
        if (j & JOB_SETUP) do_setup();
        if (j & JOB_AUTOLOGIN) do_autologin();
        if (j & JOB_USERS) read_users();
        if (j & JOB_DESKTOP) restart_desktop();
    }
}

static void post(int job)
{
    jobs |= job;
    sem_post(&work);
}

void session_post_admin(void) { post(JOB_ADMIN); }
void session_post_setup(void) { post(JOB_SETUP); }

/* Started live from the install stick: an account "guest", administrator, no password, signed in at boot, in place
 * of the first start's questions; the Setup Assistant is for the installed system (docs/system/installer-design.md, "Live"). */
static void live_guest(void)
{
    if (!system_live() || vfs_disk_problem() || !user_setup_needed()) return;
    int r = user_create("guest", "", true);
    if (!r) r = user_set_full_name("guest", "Guest");
    if (!r) r = user_set_autologin("guest", true);
    if (r) kprintf("[session] live guest not made: %d\n", r);
}

void session_init(void)
{
    sem_init(&work, 0);
    user_password_hook = password_changed;
    user_removed_hook = user_removed;
    user_consent_hook = session_admin_use;
    live_guest();
    read_users();
    static bool booted;                 /* automatic login is for the start of the machine only */
    if (task_create("session", session_task, NULL, 8192, 2, NULL) < 0) kprintf("[gui] cannot start the session task\n");
    else if (!booted) post(JOB_AUTOLOGIN);
    booted = true;
}

void session_desktop_gone(void)
{
    if (state != SESSION_NONE) post(JOB_DESKTOP);
}

int session_lock(void)
{
    int r = -1;
    gui_lock();
    if (state == SESSION_ACTIVE) {
        notify(SESSION_EV_LOCK, NULL);              /* listeners wipe their secrets before the screen counts as locked */
        clip_wipe_secret();                     /* a copied password does not wait on the clipboard behind the lock */
        state = SESSION_LOCKED;
        lock_count++;
        publish();
        admin_session_changed();
        handoff_session_changed();
        filepick_cancel_all();
        keyask_cancel_all();
        epoch++;
        pw_clear();
        note[0] = 0;
        hot = pressed = HIT_NONE;
        menu_open = false;
        gui_shield_changed(true);
        read_alarm();                           /* one that is ringing shows with the first frame */
        gui_session_event(SESSION_LOCKED);
        post(JOB_USERS);                        /* the password or the picture may have changed since signing in */
    }
    if (state == SESSION_LOCKED) r = 0;
    gui_unlock();
    return r;
}

int session_logout(void)
{
    int r = -1;
    gui_lock();
    if (state != SESSION_NONE && (current_task->uid == 0 || current_task->uid == who.uid)) {
        notify(SESSION_EV_LOGOUT, NULL);           /* before any app is asked to close */
        state = SESSION_NONE;
        publish();
        admin_session_changed();
        handoff_session_changed();
        filepick_cancel_all();
        keyask_cancel_all();
        epoch++;
        busy = leaving = true;
        pw_clear();
        note[0] = 0;
        hot = pressed = HIT_NONE;
        menu_open = false;
        gui_shield_changed(true);
        post(JOB_LOGOUT);
        r = 0;
    }
    gui_unlock();
    return r;
}

int session_login(const char *user, int with_autostart)
{
    struct user u;
    if (current_task->uid != 0 || user_by_name(user, &u) || u.uid == 0) return -1;    /* no desktop for root */
    bool has_pw = user_password_state(user) == PW_OK;
    int r = -1;
    uint32_t signin = 0;
    gui_lock();
    if (state == SESSION_NONE && !busy) { enter(&u, has_pw, NULL); r = 0; signin = signins; }
    gui_unlock();
    if (!r) { setting_set_str("session.last_user", u.name); prepare_home(&u); svc_session_start(u.uid); }
    if (!r && with_autostart) { autostart(signin); login_items(signin); }
    return r;
}

/* ---- the shield: layout, drawing, input ----
 * The look is the boards LoginLight, LoginDark, LoginStates and Setup*, and docs/ui/design-system.md: a plain
 * desktop color, the clock and date above a 264 px box, and a 24 px bar at the bottom. Every size and color
 * is a UI_DS_ token of include/uitheme.h. */
struct rect { int x, y, w, h; };
struct layout {
    int W, H;
    struct rect box, tile, field, go, prev, next, power, net, lang, menu, item[2], alarm_btn[2];
    int clock_y, date_y, from_y, name_y, err_y;
    int alarm;                                  /* buttons of the ringing alarm shown, 0 = no alarm */
    bool first, pick, power_on, has_pw;
    struct privsign sign[PRIV_KINDS];
    int nsigns;
    const char *net_text, *lang_text, *label, *error;
    char errbuf[32];
    int wait;
};

#define DS(n)        (dk ? UI_DS_DARK_##n : UI_DS_LIGHT_##n)
#define NET_ICON_GAP UI_DS_SP3          /* between a block's icon and its text */
#define TEXT_PAD     (UI_DS_BORDER + UI_DS_SP4)     /* from a field's outer edge */
#define BTN_PAD      (UI_DS_BTN_PAD + UI_DS_BORDER)     /* from a button's outer edge */
static const char *const menu_label[2] = { "Restart", "Shut down" };

static bool first_start(void) { return setup && state == SESSION_NONE && !leaving; }

/* Top of a text of this face so that it sits in the middle of a line or control h pixels high */
static int text_top(int y, int h, int font) { return y + (h - gfx_font_height(font)) / 2; }

/* May the button of the box be pressed now? */
static bool can_submit(void)
{
    return !busy && !leaving && !screen_wait() && (ncand || state == SESSION_LOCKED);
}

/* The line under the field, or NULL: a wrong password, the wait before the next attempt, an account that
 * cannot sign in. Nothing else is written there. */
static const char *error_line(struct layout *l)
{
    if (leaving || first_start()) return NULL;
    if (!ncand && state == SESSION_NONE) {
        const char *disk = vfs_disk_problem();         /* no disk, no accounts: say why */
        return disk ? disk : "No account can sign in here";
    }
    if (busy) return NULL;
    if (l->wait) { ksnprintf(l->errbuf, sizeof(l->errbuf), "Try again in %d s", l->wait); return l->errbuf; }
    return note[0] ? note : NULL;
}

/* Clock, date and box form one group, centred as it is without an error line: with one the box grows
 * downwards and nothing above it moves. */
static void layout(struct layout *l)
{
    memset(l, 0, sizeof(*l));
    win_screen_size(&l->W, &l->H);
    l->first = first_start();
    l->has_pw = target_has_pw();
    l->pick = state == SESSION_NONE && ncand > 1 && !leaving && !l->first;
    l->power_on = state == SESSION_NONE && !leaving;
    l->wait = screen_wait();
    l->label = state == SESSION_LOCKED ? "Unlock" : "Log in";
    l->error = error_line(l);

    int edge = UI_DS_BORDER + UI_DS_LOGIN_PAD;      /* from the outside of the box to its content */
    int box_h = 2 * edge + UI_DS_LOGIN_AVATAR + UI_DS_SP4 + UI_DS_LINE_H + UI_DS_SP4 + UI_DS_CTRL_H;
    /* a ringing alarm takes the date's place: its title, who it is from when that is an installed app (any app
     * chooses its title), and its buttons */
    l->alarm = state == SESSION_LOCKED && !leaving && alarm_now.id ? alarm_buttons() : 0;
    int from_h = l->alarm && !alarm_now.system ? UI_DS_SMALL_LINE_H : 0;
    int under = UI_DS_LINE_H + (l->alarm ? from_h + ALARM_GAP + UI_DS_CTRL_H : 0);
    int group = UI_DS_LARGE_LINE_H + UI_DS_SP4 + under + UI_DS_SP7 + box_h;
    l->clock_y = (l->H - group) / 2;
    l->date_y = l->clock_y + UI_DS_LARGE_LINE_H + UI_DS_SP4;
    l->from_y = l->date_y + UI_DS_LINE_H;
    int bx[2] = { 0, 0 }, all = 0;
    for (int i = 0; i < l->alarm; i++) {
        bx[i] = gfx_text_width(GFX_SMALL, alarm_now.action[i]) + 2 * BTN_PAD;
        if (i == l->alarm - 1 && bx[i] < ALARM_BTN_W) bx[i] = ALARM_BTN_W;
        all += bx[i] + (i ? UI_DS_CTRL_GAP : 0);
    }
    for (int i = 0, x = (l->W - all) / 2; i < l->alarm; x += bx[i] + UI_DS_CTRL_GAP, i++)
        l->alarm_btn[i] = (struct rect){ x, l->from_y + from_h + ALARM_GAP, bx[i], UI_DS_CTRL_H };
    l->box = (struct rect){ (l->W - UI_DS_LOGIN_BOX_W) / 2, l->date_y + under + UI_DS_SP7, UI_DS_LOGIN_BOX_W, box_h };
    l->tile = (struct rect){ l->box.x + (l->box.w - UI_DS_LOGIN_AVATAR) / 2, l->box.y + edge, UI_DS_LOGIN_AVATAR, UI_DS_LOGIN_AVATAR };
    int by = l->tile.y + (UI_DS_LOGIN_AVATAR - UI_DS_CTRL_H) / 2;
    l->prev = (struct rect){ l->tile.x - UI_DS_SP5 - UI_DS_ICON_BTN_W, by, UI_DS_ICON_BTN_W, UI_DS_CTRL_H };
    l->next = (struct rect){ l->tile.x + l->tile.w + UI_DS_SP5, by, UI_DS_ICON_BTN_W, UI_DS_CTRL_H };
    l->name_y = l->tile.y + UI_DS_LOGIN_AVATAR + UI_DS_SP4;
    int row = l->name_y + UI_DS_LINE_H + UI_DS_SP4, inner = l->box.w - 2 * edge;
    int bw = gfx_text_width(GFX_SMALL, l->label) + 2 * BTN_PAD;
    l->go = (struct rect){ l->box.x + edge + inner - bw, row, bw, UI_DS_CTRL_H };
    l->field = (struct rect){ l->box.x + edge, row, inner - bw - UI_DS_SP2, UI_DS_CTRL_H };
    l->err_y = row + UI_DS_CTRL_H + UI_DS_SP2;
    if (l->error) l->box.h += UI_DS_SP2 + UI_DS_SMALL_LINE_H;

    /* the bar at the bottom: version left; input language, network and the power cell right */
    int y = l->H - UI_DS_BAR_H, r = l->W;
    if (l->power_on) {
        l->power = (struct rect){ r - UI_DS_BAR_CELL, y, UI_DS_BAR_CELL, UI_DS_BAR_H };
        r = l->power.x - UI_DS_BLOCK_GAP;
    }
    l->net_text = gui_net_label();
    int nw = 2 * UI_DS_BLOCK_PAD + UI_DS_ICON + NET_ICON_GAP + gfx_text_width(GFX_SMALL, l->net_text);
    l->net = (struct rect){ r - nw, y, nw, UI_DS_BAR_H };
    r = l->net.x - UI_DS_BLOCK_GAP;
    l->lang_text = im_current()->label;
    int lw = 2 * UI_DS_BLOCK_PAD + gfx_text_width(GFX_SMALL, l->lang_text);
    l->lang = (struct rect){ r - lw, y, lw, UI_DS_BAR_H };
    /* who records behind the locked screen is shown here too; the signs are not clickable */
    l->nsigns = privsign_layout(l->lang.x - UI_DS_BLOCK_GAP, l->sign);

    /* the menu of the power cell opens upwards from the bar, at the right edge */
    int mh = 2 * (UI_DS_BORDER + UI_DS_MENU_PAD_Y) + 2 * UI_DS_ROW_H;
    l->menu = (struct rect){ l->W - UI_DS_START_W, y - mh, UI_DS_START_W, mh };
    for (int i = 0; i < 2; i++)
        l->item[i] = (struct rect){ l->menu.x + UI_DS_BORDER, l->menu.y + UI_DS_BORDER + UI_DS_MENU_PAD_Y + i * UI_DS_ROW_H,
                                    l->menu.w - 2 * UI_DS_BORDER, UI_DS_ROW_H };
}

bool session_wheel(int value)
{
    if (!first_start() || !value) return false;
    setup_wheel(-value);                            /* the wheel turned up: the list goes back */
    gui_redraw();
    return true;
}

/* Once a second while the shield is up: has what it shows changed by itself (the minute of the clock, the
 * countdown to the next attempt)? Call with the lock held. */
bool session_tick(void)
{
    static uint32_t minute;
    static int waited;
    if (setup && state == SESSION_NONE && !busy && ticks - users_read_at > 2000) { users_read_at = ticks | 1; post(JOB_USERS); }
    uint32_t m = time_local(time_now()) / 60;
    int w = screen_wait();
    bool changed = m != minute || w != waited;
    if (read_alarm()) changed = true;
    if (first_start() && setup_tick()) changed = true;
    minute = m;
    waited = w;
    return changed;
}

static bool in_rect(const struct rect *r, int x, int y)
{
    return x >= r->x && x < r->x + r->w && y >= r->y && y < r->y + r->h;
}

static int hit(const struct layout *l, int x, int y)
{
    if (leaving) return HIT_NONE;
    if (menu_open && l->power_on) {
        if (in_rect(&l->item[0], x, y)) return HIT_RESTART;
        if (in_rect(&l->item[1], x, y)) return HIT_OFF;
    }
    if (l->power_on && in_rect(&l->power, x, y)) return HIT_POWER;
    if (l->first) return HIT_NONE;                  /* the first-start screen has fields of its own */
    for (int i = 0; i < l->alarm; i++)              /* the pointer only: every key belongs to the password field */
        if (in_rect(&l->alarm_btn[i], x, y)) return HIT_ALARM0 + i;
    if (can_submit() && in_rect(&l->go, x, y)) return HIT_GO;
    if (l->pick && in_rect(&l->prev, x, y)) return HIT_PREV;
    if (l->pick && in_rect(&l->next, x, y)) return HIT_NEXT;
    return HIT_NONE;
}

static void ctext(struct gfx_surface *s, int font, int cx, int y, const char *t, uint32_t c)
{
    gfx_text(s, font, cx - gfx_text_width(font, t) / 2, y, t, c);
}

/* A control with a 1 px border: the fill, then the outline */
static void outlined(struct gfx_surface *s, const struct rect *r, int radius, uint32_t fill, uint32_t line)
{
    gfx_rrect(s, r->x, r->y, r->w, r->h, radius, fill);
    gfx_rrect_border(s, r->x, r->y, r->w, r->h, radius, UI_DS_BORDER, line);
}

/* color a of opacity alpha (of 255) over color b */
static uint32_t mix(uint32_t a, uint32_t b, unsigned alpha)
{
    uint32_t out = 0xFF000000u;
    for (int shift = 0; shift < 24; shift += 8)
        out |= ((((a >> shift) & 0xFF) * alpha + ((b >> shift) & 0xFF) * (255 - alpha) + 127) / 255) << shift;
    return out;
}

static void icon_button(struct gfx_surface *s, const struct rect *r, int which, const char *icon, bool dk)
{
    outlined(s, r, UI_DS_RADIUS, pressed == which ? DS(LINE) : hot == which ? DS(HOVER) : DS(SURFACE), DS(LINE));
    icon10(s, icon, r->x + (r->w - ICON10) / 2, r->y + (r->h - ICON10) / 2, DS(TEXT));
}

/* The account's picture, or its initial on a color (the colors in turn by uid). The screen decodes no file of a
 * user: its own picture is the pixels the system stored. Call with the lock held. */
static void draw_picture(struct gfx_surface *s, const struct rect *r, const char *name)
{
    static uint32_t pixels[AVATAR_LARGE * AVATAR_LARGE];
    int id = state == SESSION_LOCKED ? who_pic : ncand ? cand_pic[sel] : 0;
    int uid = state == SESSION_LOCKED ? who.uid : ncand ? cand[sel].uid : 0;
    uint32_t *own = id == AVATAR_OWN ? state == SESSION_LOCKED ? who_img : ncand ? cand_img[sel] : NULL : NULL;
    if (own || avatar_pixels(id, AVATAR_LARGE, pixels)) {
        struct gfx_surface picture;
        gfx_surface_init(&picture, own ? own : pixels, AVATAR_LARGE, AVATAR_LARGE, AVATAR_LARGE);
        if (s->scale && s->scale != 100) {          /* a picture: stretched to its place */
            const int x = gfx_px(r->x, s->scale), y = gfx_px(r->y, s->scale);
            const int clip[4] = { s->cx0, s->cy0, s->cx1, s->cy1 };
            winlayers_blend(s->px, s->stride, clip, picture.px, AVATAR_LARGE, AVATAR_LARGE, x, y,
                            gfx_px(r->x + r->w, s->scale) - x, gfx_px(r->y + r->h, s->scale) - y, 255, 0);
        } else gfx_blit(s, r->x, r->y, &picture, 0, 0, r->w, r->h);
        return;
    }
    char initial[2] = { name[0] >= 'a' && name[0] <= 'z' ? (char)(name[0] - 32) : (name[0] ? name[0] : '?'), 0 };
    gfx_fill(s, r->x, r->y, r->w, r->h, uid & 1 ? UI_DS_BLUE : UI_DS_PINK);
    ctext(s, GFX_LARGE, r->x + r->w / 2, text_top(r->y, r->h, GFX_LARGE), initial, UI_DS_LIGHT_ON_ACCENT);
}

/* The title and the buttons of the ringing alarm, where the date otherwise is. The last button is the default
 * one. The entry's text under the title is not shown: the screen is locked. */
static void draw_alarm(struct gfx_surface *s, const struct layout *l, bool dk)
{
    int mid = l->W / 2;
    ctext(s, GFX_BODY, mid, text_top(l->date_y, UI_DS_LINE_H, GFX_BODY), alarm_now.title, DS(TEXT));
    if (!alarm_now.system) {
        char from[NOTIFY_APP_MAX + 8];
        ksnprintf(from, sizeof(from), "app:%s", alarm_now.app);
        ctext(s, GFX_SMALL, mid, text_top(l->from_y, UI_DS_SMALL_LINE_H, GFX_SMALL), from, DS(DIM));
    }
    for (int i = 0; i < l->alarm; i++) {
        const struct rect *r = &l->alarm_btn[i];
        int which = HIT_ALARM0 + i;
        bool main = i == l->alarm - 1;
        if (main)
            gfx_rrect(s, r->x, r->y, r->w, r->h, UI_DS_RADIUS,
                      pressed == which ? DS(DEFAULT_PRESSED) : hot == which ? DS(DEFAULT_HOVER) : UI_DS_PINK);
        else
            outlined(s, r, UI_DS_RADIUS, pressed == which ? DS(LINE) : hot == which ? DS(HOVER) : DS(SURFACE), DS(LINE));
        ctext(s, GFX_SMALL, r->x + r->w / 2, text_top(r->y, r->h, GFX_SMALL), alarm_now.action[i],
              main ? DS(ON_ACCENT) : DS(TEXT));
    }
}

/* Clock, date and the box with the account: the login and the lock screen */
static void draw_login(struct gfx_surface *s, const struct layout *l, bool dk)
{
    static const char *const days[] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
    static const char *const months[] = { "January", "February", "March", "April", "May", "June", "July", "August",
                                          "September", "October", "November", "December" };
    char buf[48];
    int mid = l->W / 2;
    uint32_t text = DS(TEXT), on = DS(ON_ACCENT), now = time_now();
    if (now) {
        struct datetime d;
        time_to_date(time_local(now), &d);
        if (setting_get_int("menubar.clock24", 1)) ksnprintf(buf, sizeof(buf), "%02u:%02u", d.hour, d.minute);
        else ksnprintf(buf, sizeof(buf), "%u:%02u %s", d.hour % 12 ? d.hour % 12 : 12, d.minute, d.hour < 12 ? "AM" : "PM");
        ctext(s, GFX_LARGE, mid, text_top(l->clock_y, UI_DS_LARGE_LINE_H, GFX_LARGE) - 1, buf, text);     /* the digits sit low */
        ksnprintf(buf, sizeof(buf), "%s %u %s", days[d.weekday % 7], d.day, months[(d.month + 11) % 12]);
        if (!l->alarm) ctext(s, GFX_BODY, mid, text_top(l->date_y, UI_DS_LINE_H, GFX_BODY), buf, DS(DIM));
    }
    if (l->alarm) draw_alarm(s, l, dk);

    outlined(s, &l->box, UI_DS_RADIUS, DS(BG), DS(LINE));
    const char *name = target_name();
    draw_picture(s, &l->tile, name);
    if (l->pick) {
        icon_button(s, &l->prev, HIT_PREV, "back", dk);
        icon_button(s, &l->next, HIT_NEXT, "fwd", dk);
    }
    ctext(s, GFX_BOLD, mid, text_top(l->name_y, UI_DS_LINE_H, GFX_BOLD), name[0] ? name : "No account", text);

    /* the password field: the only one on the screen, so it always has the keyboard and shows no ring */
    const struct rect *f = &l->field;
    bool off = l->wait || leaving;
    int tx = f->x + TEXT_PAD, ty = text_top(f->y, f->h, GFX_SMALL);
    outlined(s, f, UI_DS_RADIUS, DS(BG), off ? mix(DS(LINE), DS(BG), 115) : note[0] && !pwlen ? UI_DS_RED : DS(LINE));
    if (l->has_pw) {
        int chars = 0, max = (f->w - 2 * UI_DS_SP4 - UI_DS_CARET_W) / UI_DS_SMALL_CELL_W;
        for (int i = 0; i < pwlen; i++) if ((pw[i] & 0xC0) != 0x80) chars++;      /* one mark per character, not per byte */
        if (chars > max) chars = max;
        if (!chars) gfx_text(s, GFX_SMALL, tx, ty, "Password", off ? mix(DS(DIM), DS(BG), 115) : DS(DIM));
        for (int i = 0; i < chars; i++) gfx_text(s, GFX_SMALL, tx + i * UI_DS_SMALL_CELL_W, ty, "*", text);
        if (chars && !busy) gfx_fill(s, tx + chars * UI_DS_SMALL_CELL_W + 1, f->y + UI_DS_SP3 / 2, UI_DS_CARET_W, f->h - UI_DS_SP3, text);
    }

    const struct rect *g = &l->go;
    int gy = text_top(g->y, g->h, GFX_SMALL);
    if (off) {
        outlined(s, g, UI_DS_RADIUS, DS(DEFAULT_DISABLED), DS(DEFAULT_DISABLED));
        ctext(s, GFX_SMALL, g->x + g->w / 2, gy, l->label, DS(ON_DEFAULT_DISABLED));
    } else {
        gfx_rrect(s, g->x, g->y, g->w, g->h, UI_DS_RADIUS,
                  pressed == HIT_GO ? DS(DEFAULT_PRESSED) : hot == HIT_GO ? DS(DEFAULT_HOVER) : UI_DS_PINK);
        ctext(s, GFX_SMALL, g->x + g->w / 2, gy, l->label, on);
    }
    if (l->error) gfx_text(s, GFX_SMALL, f->x, text_top(l->err_y, UI_DS_SMALL_LINE_H, GFX_SMALL), l->error, DS(TEXT_RED));
}

static void draw_bar(struct gfx_surface *s, const struct layout *l, bool dk)
{
    uint32_t text = DS(TEXT), on = DS(ON_ACCENT);
    int y = l->H - UI_DS_BAR_H, ty = text_top(y, UI_DS_BAR_H, GFX_SMALL), iy = y + (UI_DS_BAR_H - UI_DS_ICON) / 2;
    gfx_fill(s, 0, y, l->W, UI_DS_BAR_H, DS(BAR_BG));
    gfx_text(s, GFX_SMALL, UI_DS_BLOCK_PAD, ty, "MeoOS " C3OS_VERSION, text);
    gfx_text(s, GFX_SMALL, l->lang.x + UI_DS_BLOCK_PAD, ty, l->lang_text, text);
    icon12(s, "net", l->net.x + UI_DS_BLOCK_PAD, iy, text);
    gfx_text(s, GFX_SMALL, l->net.x + UI_DS_BLOCK_PAD + UI_DS_ICON + NET_ICON_GAP, ty, l->net_text, text);
    for (int i = 0; i < l->nsigns; i++) privsign_draw(s, &l->sign[i], y);
    if (!l->power_on) return;
    gfx_fill(s, l->power.x, l->power.y, l->power.w, l->power.h, menu_open ? UI_DS_PINK : UI_DS_RED);
    icon12(s, "power", l->power.x + (l->power.w - UI_DS_ICON) / 2, iy, on);
    if (!menu_open) return;
    gfx_fill(s, l->menu.x, l->menu.y, l->menu.w, l->menu.h, DS(BAR_BG));
    gfx_rrect_border(s, l->menu.x, l->menu.y, l->menu.w, l->menu.h, UI_DS_RADIUS_NONE, UI_DS_BORDER, DS(LINE));
    for (int i = 0; i < 2; i++) {
        bool sel = hot == (i ? HIT_OFF : HIT_RESTART);
        const struct rect *it = &l->item[i];
        uint32_t fg = sel ? on : text;
        if (sel) gfx_fill(s, it->x, it->y, it->w, it->h, UI_DS_PINK);
        icon12(s, i ? "power" : "fwd", it->x + UI_DS_BTN_PAD, it->y + (it->h - UI_DS_ICON) / 2, fg);
        gfx_text(s, GFX_BODY, it->x + 2 * UI_DS_BTN_PAD + UI_DS_ICON, text_top(it->y, it->h, GFX_BODY), menu_label[i], fg);
    }
}

void session_draw(struct gfx_surface *s, int mx, int my, bool caps)
{
    struct layout l;
    (void)caps;                                     /* the design has no place for a Caps Lock note */
    layout(&l);
    hot = hit(&l, mx, my);
    bool dk = setting_get_int("ui.dark", 0) != 0;
    gfx_fill(s, 0, 0, l.W, l.H, DS(DESKTOP));
    if (l.first) setup_draw(s);                     /* no clock at first start: it may be wrong */
    else draw_login(s, &l, dk);
    if (state == SESSION_LOCKED)                    /* what plays: never at log in or first start */
        media_draw_card(s, l.box.x, l.box.y + l.box.h + MEDIA_CARD_GAP, l.box.w, dk);
    draw_bar(s, &l, dk);
}

static void submit(void)
{
    if (busy || screen_wait() || (!ncand && state == SESSION_NONE)) return;
    if (target_has_pw() && !pwlen) return;
    busy = true;
    auth_epoch = epoch;
    post(JOB_AUTH);
}

static void pick(int step)
{
    if (state != SESSION_NONE || ncand < 2 || busy) return;
    sel = (sel + step + ncand) % ncand;
    pw_clear();
    note[0] = 0;
}

/* The list of accounts may have changed on the console: look again when somebody uses the login screen */
static void touch(void)
{
    if (state == SESSION_NONE && !busy && ticks - users_read_at > 5000) { users_read_at = ticks | 1; post(JOB_USERS); }
}

void session_key(uint32_t key, uint32_t ch, unsigned mods)
{
    touch();
    if (key == WK_ESC && menu_open) { menu_open = false; gui_redraw(); return; }
    if (busy) return;
    if (first_start()) { setup_key(key, ch, mods); gui_redraw(); return; }
    /* the field takes no input until the next attempt is allowed */
    if (screen_wait() && key != WK_UP && key != WK_DOWN && key != WK_TAB) return;
    if (key == WK_ENTER) submit();
    else if (key == WK_BACKSPACE) {
        while (pwlen > 0 && (pw[--pwlen] & 0xC0) == 0x80) pw[pwlen] = 0;
        pw[pwlen] = 0;
    } else if (key == WK_ESC) pw_clear();
    else if (key == WK_UP) pick(-1);
    else if (key == WK_DOWN || key == WK_TAB) pick(1);
    else if (key < 0x100 && ch >= 0x20 && ch != 0x7F && !(mods & (WIN_MOD_CTRL | WIN_MOD_ALT)) && target_has_pw()) {
        char u[4];
        int n = utf8_put(u, ch);
        if (pwlen + n < PW_MAX) { memcpy(pw + pwlen, u, (size_t)n); pwlen += n; note[0] = 0; }
        crypto_wipe(u, sizeof(u));
    }
    gui_redraw();
}

/* A control acts when the button is released over it, as everywhere else in the system */
void session_click(int x, int y)
{
    struct layout l;
    touch();
    layout(&l);
    if (state == SESSION_LOCKED)                    /* the card's buttons; the password field is not touched */
        media_card_press(l.box.x, l.box.y + l.box.h + MEDIA_CARD_GAP, l.box.w, x, y);
    pressed = hit(&l, x, y);
    if (pressed == HIT_ALARM0 || pressed == HIT_ALARM1) {
        alarm_pressed = alarm_now.id;
        if (ticks - alarm_since < ALARM_ARM_MS) pressed = HIT_NONE;
    }
    if (pressed != HIT_POWER && pressed != HIT_RESTART && pressed != HIT_OFF) menu_open = false;
    gui_redraw();
}

void session_release(int x, int y)
{
    struct layout l;
    layout(&l);
    int was = pressed;
    pressed = HIT_NONE;
    gui_redraw();
    if (state == SESSION_LOCKED) media_card_release(l.box.x, l.box.y + l.box.h + MEDIA_CARD_GAP, l.box.w, x, y);
    if (l.first && was == HIT_NONE) setup_click(x, y);
    if (was == HIT_NONE || hit(&l, x, y) != was) return;
    switch (was) {
    case HIT_ALARM0:
    case HIT_ALARM1:
        /* only the alarm the button was pressed for; its owner is told in this task, under the lock */
        if (alarm_now.id == alarm_pressed) notify_alarm_press(alarm_pressed, was - HIT_ALARM0);
        read_alarm();
        break;
    case HIT_GO: submit(); break;
    case HIT_PREV: pick(-1); break;
    case HIT_NEXT: pick(1); break;
    case HIT_POWER: menu_open = !menu_open; break;
    case HIT_RESTART: system_shutdown(true); break;     /* settings, the log and open files are written first */
    case HIT_OFF: system_shutdown(false); break;
    default: break;
    }
}

bool session_hover(int x, int y)
{
    struct layout l;
    layout(&l);
    return hit(&l, x, y) != hot;
}

/* ---- console command ---- */

/* "session events": a listener that prints what listeners receive (for whoever writes one). Of a key only
 * a 16-bit tag is shown, enough to see that two events carried the same key. The tag is a hash of the key
 * and a random value made at first use and never shown, so the log cannot be used to test password guesses. */
static struct { uint8_t type, has; uint16_t uid, tag, old_tag; char name[USER_NAME_MAX]; } ev_log[8];
static volatile uint32_t ev_head;
static uint8_t tag_salt[16];
static bool tag_salted;

static uint16_t key_tag(const uint8_t *key)
{
    struct sha256 h;
    uint8_t d[32];
    sha256_init(&h);
    sha256_update(&h, tag_salt, sizeof(tag_salt));
    sha256_update(&h, key, SESSION_KEY_LEN);
    sha256_final(&h, d);
    uint16_t tag = (uint16_t)(d[0] << 8 | d[1]);
    crypto_wipe(&h, sizeof(h));
    crypto_wipe(d, sizeof(d));
    return tag;
}

static void ev_listener(const struct session_event *ev, void *arg)
{
    uint32_t i = ev_head % 8;
    ev_log[i].type = (uint8_t)ev->type;
    ev_log[i].uid = (uint16_t)ev->uid;
    ev_log[i].has = (uint8_t)((ev->key ? 1 : 0) | (ev->old_key ? 2 : 0));
    ev_log[i].tag = ev->key ? key_tag(ev->key) : 0;
    ev_log[i].old_tag = ev->old_key ? key_tag(ev->old_key) : 0;
    if (ev->type == SESSION_EV_USER_REMOVED) {
        ev_log[i].has = (uint8_t)(4 | (ev->delete_secrets ? 8 : 0));
        strlcpy(ev_log[i].name, ev->name, sizeof(ev_log[i].name));
    }
    ev_head++;
}

static int watch_events(void)
{
    static const char *const names[] = { "?", "login", "lock", "unlock", "logout", "password", "user_removed" };
    uint32_t seen = ev_head;
    if (!tag_salted && random_get(tag_salt, sizeof(tag_salt))) { printf("session: no entropy yet, try again\n"); return 1; }
    tag_salted = true;
    if (session_subscribe(ev_listener, NULL)) { printf("session: no free listener slot\n"); return 1; }
    app_background();
    for (;;) {
        for (; seen != ev_head; seen++) {
            uint32_t i = seen % 8;
            kprintf("[session] event %s uid %u", names[ev_log[i].type < 7 ? ev_log[i].type : 0], ev_log[i].uid);
            if (ev_log[i].has & 4) { kprintf(" name %s delete_secrets %d\n", ev_log[i].name, ev_log[i].has >> 3 & 1); continue; }
            if (ev_log[i].has & 1) kprintf(" key tag %04x", ev_log[i].tag); else kprintf(" no key");
            if (ev_log[i].has & 2) kprintf(" old key tag %04x", ev_log[i].old_tag);
            kprintf("\n");
        }
        task_sleep(100);
    }
}

APP(session, "[lock | logout | login <user> [-n] | events]", "graphical session: show its state, lock it, end it, or (root) start one or log its events")
{
    static const char *const names[] = { "none (login screen)", "active", "locked" };
    if (!win_available()) { printf("session: no display\n"); return 1; }
    if (argc == 1) {
        struct user u;
        int uid = session_uid();
        printf("%s", names[session_state()]);
        if (uid >= 0 && !user_by_uid((uint16_t)uid, &u)) printf(", user %s", u.name);
        printf("\n");
        return 0;
    }
    int r;
    if (!strcmp(argv[1], "events") && argc == 2) return current_task->uid ? 1 : watch_events();
    if (!strcmp(argv[1], "lock") && argc == 2) r = session_lock();
    else if (!strcmp(argv[1], "logout") && argc == 2) r = session_logout();
    else if (!strcmp(argv[1], "login") && argc <= 4) {
        const char *user = NULL;
        int start = 1;
        for (int i = 2; i < argc; i++) { if (!strcmp(argv[i], "-n")) start = 0; else user = argv[i]; }
        r = user ? session_login(user, start) : -1;
    } else return USAGE;
    if (r) printf("session: %s: not possible now (see 'session', or not permitted)\n", argv[1]);
    return r ? 1 : 0;
}
