/* An administrator's consent to one action (include/session.h, docs/ui/login-lock.md): the grants, and the
 * dialog that asks for the administrator's password.
 *
 * The dialog is part of the display server, like the lock screen: the program that asks names only the action
 * and its target, never sees the password, and cannot draw over the dialog or type into it (injected input is
 * dropped while it is up). The question is worded here, from those two names, so a program cannot make the
 * administrator believe something else is being approved.
 *
 * A grant belongs to one task, one action, one target and one session, lasts SESSION_ADMIN_MS and is used up
 * by the first session_admin_use() that names it. Everything here is guarded by the display server's lock. */
#include "gui_session.h"
#include "users.h"
#include "pkg.h"           /* PKG_ID_MAX, PKG_REPO_URL_MAX */
#include "kmod.h"          /* kmod_name_ok() */
#include "win.h"
#include "vfs.h"
#include "settings.h"
#include "uitheme.h"
#include "monocypher.h"     /* crypto_wipe() */
#include "disks.h"          /* disk_consent_words() */
#include "handoff_server.h"
#include "firmware.h"
#include <string.h>

#define GRANTS      4
#define ACTION_MAX  24
#define PW_MAX      (USER_PASSWORD_MAX + 1)

struct grant { int task; uint32_t serial, gen, until; bool app; char action[ACTION_MAX], target[SESSION_ADMIN_TARGET_MAX]; };
static struct grant grants[GRANTS];
static uint32_t gen;                    /* moves at every lock, log out and sign-in: older grants are dead */

enum { F_NAME, F_PASSWORD, F_SERIAL };
enum { HIT_NONE, HIT_NAME, HIT_PASSWORD, HIT_SERIAL, HIT_CANCEL, HIT_GO };

static struct {
    bool open, busy;
    uint32_t seq;                       /* which dialog this is: a new one for every request */
    int result;                         /* -1 while the dialog waits, else SESSION_ADMIN_* */
    struct grant want;                  /* what a right password records */
    char question[64];
    char detail[2][52];                 /* more lines under the question, "" = none (a repository's) */
    char id[PKG_ID_MAX];                /* a row of its own under those lines: an install's app id; "" = none */
    char address[PKG_REPO_URL_MAX];     /* and one under that, never shortened; "" = none */
    const char *verb;
    bool repository, danger;            /* about a repository: the lines are dim; the confirming button is red */
    char name[USER_NAME_MAX];           /* the administrator */
    char tail[DISK_TAIL_MAX];           /* "disk-...": what must be typed besides the password, else "" */
    char serial[DISK_TAIL_MAX];         /* and what was typed */
    int seriallen;
    char pw[PW_MAX];
    int namelen, pwlen, field;
    bool wrong;
    bool live;                          /* started from the stick: no name, no password (system_live) */
    int waited;                         /* the countdown last drawn */
} dlg;

/* ---- grants ---- */
static struct task *caller_app(void) { return current_task->app ? &tasks[current_task->app] : current_task; }

/* Call with the lock held */
static void record(const struct grant *g)
{
    int slot = -1, oldest = 0;
    for (int i = 0; i < GRANTS; i++) {
        struct grant *o = &grants[i];
        if (o->action[0] && ((int32_t)(o->until - ticks) <= 0 || !task_alive(o->task, o->serial))) o->action[0] = 0;
        if (o->action[0] && o->task == g->task && o->serial == g->serial && !strcmp(o->action, g->action) &&
            !strcmp(o->target, g->target)) { slot = i; break; }
        if (!o->action[0]) { if (slot < 0) slot = i; }
        else if ((int32_t)(o->until - grants[oldest].until) < 0) oldest = i;
    }
    if (slot < 0) slot = oldest;
    grants[slot] = *g;
    grants[slot].gen = gen;
    grants[slot].until = ticks + SESSION_ADMIN_MS;
}

/* "sha256:" and 64 lowercase hex digits, nothing else */
static bool image_digest(const char *t)
{
    if (strncmp(t, "sha256:", 7) || strlen(t) != 71) return false;
    for (const char *p = t + 7; *p; p++)
        if (!((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f'))) return false;
    return true;
}

/* The actions on package repositories: a digest, then what the dialog is to show (include/session.h) */
static bool of_repository(const char *action) { return !strncmp(action, "repo-", 5); }

/* A package by name: the target has the form of a repository's, "<digest> <name>", and nothing more is shown */
static bool of_package(const char *action) { return !strcmp(action, "pkg-install") || !strcmp(action, "pkg-remove"); }

static bool repo_target(const char *t)
{
    char digest[72];
    if (strlen(t) < 73 || t[71] != ' ') return false;
    for (const char *p = t + 72; *p; p++) if ((unsigned char)*p < 0x20 || *p == 0x7f) return false;    /* names are UTF-8 */
    strlcpy(digest, t, sizeof(digest));
    return image_digest(digest);
}

/* "update-install": the digest of a system image alone, or for one system app the digest, the version code (0: go
 * back to the image's copy) and the app's name (include/pkg.h, pkg_system_target) */
static bool update_target(const char *t)
{
    if (image_digest(t)) return true;
    char digest[72];
    if (strlen(t) < 75 || t[71] != ' ') return false;
    strlcpy(digest, t, sizeof(digest));
    const char *p = t + 72;
    while (*p >= '0' && *p <= '9') p++;
    if (p == t + 72 || p - (t + 72) > 10 || *p != ' ' || !p[1]) return false;
    for (p++; *p; p++) if ((unsigned char)*p < 0x20 || *p == 0x7f) return false;
    return image_digest(digest);
}

/* A driver module: the form of a system app's update, always with a version and a name */
static bool driver_target(const char *t) { return strlen(t) > 71 && update_target(t); }

/* Firmware: the digest of the file, then the name it is kept under (include/session.h) */
static bool firmware_target(const char *t)
{
    char digest[72];
    if (strlen(t) < 73 || t[71] != ' ') return false;
    strlcpy(digest, t, sizeof(digest));
    return image_digest(digest) && firmware_name_ok(t + 72);
}

static bool fill_grant(struct grant *g, const char *action, const char *target)
{
    struct task *me = caller_app();
    if (!action || !target || !action[0] || !target[0] || strlen(action) >= ACTION_MAX) return false;
    /* never cut to fit: a longer target is refused */
    if (strlen(target) >= sizeof(g->target)) return false;
    if (of_repository(action) || of_package(action) ? !repo_target(target) :
        !strcmp(action, SESSION_ADMIN_UPDATE_INSTALL) ? !update_target(target) :
        !strcmp(action, "driver-install") ? !driver_target(target) :
        !strcmp(action, "firmware-install") ? !firmware_target(target) :
        !strcmp(action, "driver-remove") ? !kmod_name_ok(target) : strlen(target) >= USER_NAME_MAX) return false;
    memset(g, 0, sizeof(*g));
    g->task = me->id;
    g->serial = me->serial;
    g->app = me->proc != NULL;
    strlcpy(g->action, action, sizeof(g->action));
    strlcpy(g->target, target, sizeof(g->target));
    return true;
}

int session_admin_use(const char *action, const char *target)
{
    struct grant want;
    int ok = 0;
    if (!fill_grant(&want, action, target)) return 0;
    gui_lock();
    for (int i = 0; i < GRANTS && !ok; i++) {
        struct grant *g = &grants[i];
        if (g->task != want.task || g->serial != want.serial || strcmp(g->action, want.action) ||
            strcmp(g->target, want.target)) continue;
        ok = g->gen == gen && (int32_t)(g->until - ticks) > 0 && (!g->app || session_state() == SESSION_ACTIVE);
        memset(g, 0, sizeof(*g));       /* used up, or no longer good */
    }
    gui_unlock();
    return ok;
}

/* Is this the password of an administrator who may approve here? root is left out: it is not an account of
 * the screen. Returns SESSION_PW_*. Takes as long as the hash. */
static int check_admin(const char *admin, const char *password, int source, int *wait_s)
{
    struct user u;
    bool is = !user_by_name(admin, &u) && u.uid != 0 && user_is_admin(u.uid);
    int r = user_verify_password(admin, password, source, wait_s);
    return r == USER_VERIFY_WAIT ? SESSION_PW_WAIT : r == USER_VERIFY_OK && is ? SESSION_PW_OK : SESSION_PW_WRONG;
}

int session_admin_approve(const char *action, const char *target, const char *admin, const char *password, int *wait_s)
{
    struct grant g;
    if (wait_s) *wait_s = 0;
    /* a disk is erased or written only on the word of somebody at the screen */
    if (current_task->proc || !admin || !password || !strncmp(action, "disk-", 5) || !fill_grant(&g, action, target))
        return SESSION_PW_REFUSED;
    int r = check_admin(admin, password, USER_VERIFY_OTHER, wait_s);
    if (r) return r;
    gui_lock();
    record(&g);
    gui_unlock();
    return SESSION_PW_OK;
}

/* ---- the question ---- */

/* The next word of a target into out, moving *at past it and its space. false: none, or too long. */
static bool next_word(const char **at, char *out, size_t max)
{
    const char *end = strchr(*at, ' ');
    size_t n = end ? (size_t)(end - *at) : 0;
    if (!n || n >= max) return false;
    memcpy(out, *at, n);
    out[n] = 0;
    *at = end + 1;
    return true;
}

/* The four questions about a repository (include/session.h has the targets): sets the dim lines and the rows under
 * the question and returns what the question names, the repository or, for an install, the app. NULL: not a target. */
static const char *repository_words(const char *action, const char *target)
{
    static char word[PKG_ID_MAX];       /* guarded by the lock, as the dialog is */
    bool add = !strcmp(action, "repo-add"), remove = !strcmp(action, "repo-remove");
    bool signers = !strcmp(action, "repo-signers"), install = !strcmp(action, "repo-install");
    const char *at = target + 72;
    char url[PKG_REPO_URL_MAX], library[PKG_ID_MAX], code[11];
    uint32_t version = 0;
    if (signers && !next_word(&at, url, sizeof(url))) return NULL;          /* the repository's id */
    if (install) {                      /* the app's id, its version code and the library that comes along */
        if (!next_word(&at, dlg.id, sizeof(dlg.id)) || !next_word(&at, code, sizeof(code)) ||
            !next_word(&at, library, sizeof(library))) return NULL;
        for (const char *p = code; *p; p++) {
            if (*p < '0' || *p > '9') return NULL;
            version = version * 10 + (uint32_t)(*p - '0');
        }
    }
    /* the address, then the name: the repository's, or for an install the app's */
    if (!next_word(&at, url, sizeof(url)) || !at[0] || strlen(at) >= sizeof(word)) return NULL;
    strlcpy(word, at, sizeof(word));
    /* the whole address, for each of them: two repositories of one server differ only in the path, and the name is
     * the repository's own choice */
    strlcpy(dlg.address, url, sizeof(dlg.address));
    if (add) strlcpy(dlg.detail[0], "Not checked by MeoOS.", sizeof(dlg.detail[0]));
    if (install) {
        ksnprintf(dlg.detail[0], sizeof(dlg.detail[0]), "Version %u.%u.%u. Not checked by MeoOS.",
                  (unsigned)(version >> 20), (unsigned)(version >> 10 & 1023), (unsigned)(version & 1023));
        if (strcmp(library, "-")) ksnprintf(dlg.detail[1], sizeof(dlg.detail[1]), "Also installs %s.", library);
    }
    if (remove) strlcpy(dlg.detail[0], "Its installed apps get no more updates.", sizeof(dlg.detail[0]));
    if (signers) strlcpy(dlg.detail[0], "Its apps are now signed with other keys.", sizeof(dlg.detail[0]));
    dlg.repository = true;
    dlg.danger = remove;
    return word;
}

/* The actions a program may ask consent for, and how the dialog words them. false: not one of them, or a
 * target that has no place in a question. */
static bool describe(const char *action, const char *target)
{
    static const struct { const char *action, *format, *verb; } known[] = {
        { "user-add",       "Add user %s?",             "Add" },
        { "user-add-admin", "Add administrator %s?",    "Add" },
        { "user-delete",    "Remove %s?",               "Remove" },
        { "user-delete-data", "Erase %s and keys?",     "Remove" },      /* also what apps saved for the user */
        { "user-password",  "Change password for %s?",  "Change" },
        { "user-name",      "Change name of %s?",       "Change" },
        { "user-picture",   "Change picture of %s?",    "Change" },
        { "user-autologin", "Automatic login for %s?",  "Change" },
        { "user-promote",   "Make %s administrator?",   "Change" },
        { "user-demote",    "Make %s standard?",        "Change" },
        { "update-install", "Install update %s?",       "Install" },
        { "update-restart", "Restart to update %s?",    "Restart" },
        { "repo-add",       "Add %s?",                  "Add" },        /* the repository's name */
        { "repo-signers",   "New signers for %s?",      "Allow" },
        { "repo-remove",    "Remove %s?",               "Remove" },
        { "repo-install",   "Install %s?",              "Install" },     /* an app, from a repository */
        { "firewall",       "Change firewall %s?",      "Change" },
        { "codecs-install", "Install %s?",              "Install" },     /* the codec add-on: "Media-codecs" */
        { "codecs-remove",  "Remove %s?",               "Remove" },
        { "pkg-install",    "Install %s?",              "Install" },
        { "pkg-remove",     "Remove %s?",               "Remove" },
        { "driver-install", "Install driver %s?",       "Install" },
        { "driver-remove",  "Remove driver %s?",        "Remove" },
        { "firmware-install", "Install firmware %s?",   "Install" },
        { SESSION_ADMIN_DEVELOPER, "Developer tools for %s?", "Turn On" },
    };
    char digits[13];
    memset(dlg.detail, 0, sizeof(dlg.detail));
    dlg.id[0] = dlg.address[0] = 0;
    dlg.repository = dlg.danger = false;
    dlg.tail[0] = 0;
    if (!strncmp(action, "disk-", 5)) {     /* worded from the kernel's own list of disks */
        if (!disk_consent_words(action, target, dlg.question, dlg.detail, dlg.tail)) return false;
        dlg.verb = strcmp(action, "disk-install") ? "Erase" :
                   target[strlen(target) - 1] == 'k' ? "Reinstall" : "Erase and install";
        dlg.danger = true;
        return true;
    }
    if (!strcmp(action, SESSION_ADMIN_UPDATE_INSTALL) && target[71] == ' ') {     /* one system app */
        uint32_t v = 0;
        const char *name = target + 72;
        while (*name != ' ') v = v * 10 + (uint32_t)(*name++ - '0');
        ksnprintf(dlg.question, sizeof(dlg.question), v ? "Update %s?" : "Revert %s?", name + 1);
        if (v)
            ksnprintf(dlg.detail[0], sizeof(dlg.detail[0]), "Version %u.%u.%u", (unsigned)(v >> 20),
                      (unsigned)(v >> 10 & 1023), (unsigned)(v & 1023));
        else strlcpy(dlg.detail[0], "To the version that came with the system.", sizeof(dlg.detail[0]));
        dlg.verb = v ? "Update" : "Revert";
        return true;
    }
    if (!strcmp(action, "driver-install")) {        /* fill_grant() has checked the form */
        uint32_t v = 0;
        for (target += 72; *target != ' '; target++) v = v * 10 + (uint32_t)(*target - '0');
        static char driver[KMOD_NAME_MAX];      /* guarded by the lock, as the dialog is */
        const char *address = strchr(++target, ' ');
        size_t n = address ? (size_t)(address - target) : strlen(target);
        if (n >= sizeof(driver)) return false;
        memcpy(driver, target, n);
        driver[n] = 0;
        target = driver;
        if (!kmod_name_ok(driver)) return false;
        if (address) {                              /* from an added repository: where it comes from, whole */
            if (!address[1] || strchr(address + 1, ' ') || strlen(address + 1) >= sizeof(dlg.address)) return false;
            strlcpy(dlg.address, address + 1, sizeof(dlg.address));
            dlg.repository = true;
        }
        ksnprintf(dlg.detail[0], sizeof(dlg.detail[0]), "Version %u.%u.%u%s", (unsigned)(v >> 20),
                  (unsigned)(v >> 10 & 1023), (unsigned)(v & 1023), address ? ". Not checked by MeoOS." : "");
        /* no sandbox holds a driver: said where nobody at MeoOS has looked at it */
        strlcpy(dlg.detail[1], address ? "It gets full control of the computer." : "It is used after a restart.",
                sizeof(dlg.detail[1]));
    } else if (!strcmp(action, "firmware-install")) {   /* fill_grant() has checked the form */
        target += 72;
        const char *device = firmware_wanted(target);
        if (!device) return false;
        /* the file's own name asks the question: the folder is the vendor's, and the line is short */
        for (const char *p = target; *p; p++) if (*p == '/') target = p + 1;
        if (strlen(target) + sizeof("Install firmware ?") > sizeof(dlg.question)) return false;     /* never cut */
        ksnprintf(dlg.detail[0], sizeof(dlg.detail[0]), "For: %s. Not checked by MeoOS.", device);
        strlcpy(dlg.detail[1], "It is used after a restart.", sizeof(dlg.detail[1]));
    } else if (of_package(action)) {    /* fill_grant() has checked the form */
        target += 72;
        if (strlen(target) >= PKG_ID_MAX) return false;         /* never cut to fit */
        dlg.danger = !strcmp(action, "pkg-remove");
    } else if (of_repository(action)) { /* fill_grant() has checked the form */
        target = repository_words(action, target);
        if (!target) return false;
    } else {
        if (!strcmp(action, SESSION_ADMIN_UPDATE_INSTALL)) {
            strlcpy(digits, target + 7, sizeof(digits));
            target = digits;
        }
        for (const char *p = target; *p; p++)
            if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '-' || *p == '_' || *p == '.'))
                return false;
    }
    for (unsigned i = 0; i < sizeof(known) / sizeof(known[0]); i++) {
        if (strcmp(known[i].action, action)) continue;
        ksnprintf(dlg.question, sizeof(dlg.question), known[i].format, target);
        dlg.verb = known[i].verb;
        if (!strcmp(action, SESSION_ADMIN_DEVELOPER)) {     /* what the switch gives, in few words */
            strlcpy(dlg.detail[0], "These tools may use the network and run", sizeof(dlg.detail[0]));
            strlcpy(dlg.detail[1], "programs in your Developer folder.", sizeof(dlg.detail[1]));
        }
        return true;
    }
    return false;
}

bool admin_dialog_up(void) { return dlg.open && dlg.result < 0; }

/* Call with the lock held */
static void finish(int result)
{
    crypto_wipe(dlg.pw, sizeof(dlg.pw));
    dlg.pwlen = 0;
    dlg.busy = false;
    dlg.result = result;
    gui_modal_closed();
    gui_redraw();
}

void admin_session_changed(void)
{
    gen++;                              /* consent given before a lock, a log out or a sign-in is gone */
    memset(grants, 0, sizeof(grants));
    if (admin_dialog_up()) finish(SESSION_ADMIN_CANCELLED);
}

int session_admin_request(const char *action, const char *target)
{
    struct grant g;
    struct user me;
    if (!fill_grant(&g, action, target)) return SESSION_ADMIN_REFUSED;
    bool have_me = !session_user(&me) && user_is_admin(me.uid) && me.uid != 0;
    gui_lock();
    if (dlg.open && !task_alive(dlg.want.task, dlg.want.serial)) dlg.open = false;    /* its asker ended */
    if (dlg.open || handoff_sheet_up() || session_state() != SESSION_ACTIVE || !describe(action, target)) {
        gui_unlock();
        return SESSION_ADMIN_REFUSED;
    }
    dlg.open = true;
    uint32_t mine = ++dlg.seq;
    dlg.busy = dlg.wrong = false;
    dlg.result = -1;
    dlg.want = g;
    strlcpy(dlg.name, have_me ? me.name : "", sizeof(dlg.name));
    dlg.namelen = (int)strlen(dlg.name);
    dlg.live = system_live();
    dlg.field = dlg.live ? F_SERIAL : have_me ? F_PASSWORD : F_NAME;
    crypto_wipe(dlg.pw, sizeof(dlg.pw));          /* left over when the last asker was killed while typing */
    dlg.pwlen = 0;
    dlg.serial[0] = 0;
    dlg.seriallen = 0;
    gui_modal_opened();
    gui_unlock();

    int r = -1;
    while (r < 0) {                     /* the dialog is answered by the person at the screen */
        task_sleep(50);
        gui_lock();
        if (dlg.seq != mine) r = SESSION_ADMIN_CANCELLED;          /* not this dialog's answer */
        else if ((r = dlg.result) >= 0) dlg.open = false;
        gui_unlock();
    }
    return r;
}

/* In the "session" task: check what was typed. */
void admin_job(void)
{
    char name[USER_NAME_MAX], pw[PW_MAX];
    gui_lock();
    bool go = admin_dialog_up() && dlg.busy;
    strlcpy(name, dlg.name, sizeof(name));
    memcpy(pw, dlg.pw, sizeof(pw));
    crypto_wipe(dlg.pw, sizeof(dlg.pw));        /* emptied whatever the answer is */
    dlg.pwlen = 0;
    uint32_t asked = gen, seq = dlg.seq;
    gui_unlock();
    int r = go ? check_admin(name, pw, USER_VERIFY_SCREEN, NULL) : SESSION_PW_WRONG;
    crypto_wipe(pw, sizeof(pw));
    if (!go) return;
    gui_lock();
    if (admin_dialog_up() && asked == gen && seq == dlg.seq) {     /* the dialog the password was typed into */
        dlg.busy = false;
        if (r == SESSION_PW_OK) {
            record(&dlg.want);
            finish(SESSION_ADMIN_GRANTED);
        } else {
            dlg.wrong = true;
            dlg.field = F_PASSWORD;
            gui_redraw();
        }
    }
    gui_unlock();
}

/* ---- input (real devices only) ---- */
int utf8_put(char *u, uint32_t ch)
{
    int n = 0;
    if (ch < 0x80) u[n++] = (char)ch;
    else if (ch < 0x800) { u[n++] = (char)(0xC0 | ch >> 6); u[n++] = (char)(0x80 | (ch & 63)); }
    else if (ch < 0x10000) { u[n++] = (char)(0xE0 | ch >> 12); u[n++] = (char)(0x80 | (ch >> 6 & 63)); u[n++] = (char)(0x80 | (ch & 63)); }
    else { u[n++] = (char)(0xF0 | ch >> 18); u[n++] = (char)(0x80 | (ch >> 12 & 63)); u[n++] = (char)(0x80 | (ch >> 6 & 63)); u[n++] = (char)(0x80 | (ch & 63)); }
    return n;
}

static int wait_left(void) { return user_verify_wait(dlg.name, USER_VERIFY_SCREEN); }

/* The same text, whatever the case of its ASCII letters */
static bool same_letters(const char *a, const char *b)
{
    for (; *a && *b; a++, b++)
        if ((*a >= 'A' && *a <= 'Z' ? *a + 32 : *a) != (*b >= 'A' && *b <= 'Z' ? *b + 32 : *b)) return false;
    return *a == *b;
}

static void submit(void)
{
    if (dlg.busy || (!dlg.live && (!dlg.namelen || !dlg.pwlen || wait_left()))) return;
    if (dlg.tail[0] && !same_letters(dlg.serial, dlg.tail)) {   /* the wrong disk, or a slip: nothing is checked yet */
        dlg.field = F_SERIAL;
        return;
    }
    if (dlg.live) {                     /* the live stick's guest: the question and its button are the consent */
        record(&dlg.want);
        finish(SESSION_ADMIN_GRANTED);
        return;
    }
    dlg.busy = true;
    session_post_admin();
}

void admin_key(uint32_t key, uint32_t ch, unsigned mods)
{
    if (!admin_dialog_up()) return;
    if (key == WK_ESC) { finish(SESSION_ADMIN_CANCELLED); return; }
    if (dlg.busy) return;
    if (dlg.live && (key == WK_ENTER || key == WK_TAB || key == WK_UP || key == WK_DOWN || !dlg.tail[0])) {
        /* live: the serial's end is the only field */
        if (key == WK_ENTER) submit();
        return;
    }
    char *buf = dlg.field == F_NAME ? dlg.name : dlg.field == F_PASSWORD ? dlg.pw : dlg.serial;
    int *len = dlg.field == F_NAME ? &dlg.namelen : dlg.field == F_PASSWORD ? &dlg.pwlen : &dlg.seriallen;
    int max = dlg.field == F_NAME ? USER_NAME_MAX : dlg.field == F_PASSWORD ? PW_MAX : DISK_TAIL_MAX;
    int fields = dlg.tail[0] ? 3 : 2;
    if (key == WK_TAB || key == WK_DOWN) dlg.field = (dlg.field + 1) % fields;
    else if (key == WK_UP) dlg.field = (dlg.field + fields - 1) % fields;
    else if (key == WK_ENTER) {
        if (dlg.field == F_NAME) dlg.field = F_PASSWORD;
        else if (dlg.field == F_PASSWORD && dlg.tail[0] && !dlg.seriallen) dlg.field = F_SERIAL;
        else submit();
    } else if (key == WK_BACKSPACE) {
        while (*len > 0 && (buf[--*len] & 0xC0) == 0x80) buf[*len] = 0;
        buf[*len] = 0;
    } else if (key < 0x100 && ch >= 0x20 && ch != 0x7F && !(mods & (WIN_MOD_CTRL | WIN_MOD_ALT))) {
        char u[5] = { 0 };
        int n = utf8_put(u, ch);
        if (*len + n < max && (dlg.field != F_NAME || n == 1)) {
            memcpy(buf + *len, u, (size_t)n);
            *len += n;
            buf[*len] = 0;
            dlg.wrong = false;
        }
        crypto_wipe(u, sizeof(u));
    }
    gui_redraw();
}

/* ---- the dialog on screen (design: AdminDark, AdminLight) ---- */
#define W           360
#define PAD         8
#define ROW_H       24
#define FIELD_W     168
#define GAP         4
#define ERR_H       18
#define ADDRESS_LINE 34     /* characters of an address in one line of the window */
#define BTN_PAD     11      /* from the button's outer edge, its border included */
#define EDGE        (UI_DS_BORDER + PAD)    /* the frame does not count as padding */
#define H           152
#define H_ERR       176     /* with the line that says what is wrong */

struct rect { int x, y, w, h; };
struct layout { struct rect box, name, pw, serial, cancel, go; int question_y, err_y; bool err; };

/* How many characters of an address the next line of its row takes: all that is left if it fits, else up to the
 * last "/" that fits, else the last "." or "-", else as many as fit. */
static int address_line_length(const char *s)
{
    int n = (int)strlen(s);
    if (n <= ADDRESS_LINE) return n;
    for (int i = ADDRESS_LINE - 1; i > 0; i--) if (s[i] == '/') return i + 1;
    for (int i = ADDRESS_LINE - 1; i > 0; i--) if (s[i] == '.' || s[i] == '-') return i + 1;
    return ADDRESS_LINE;
}

/* The lines the address row takes; 0 without one */
static int address_rows(void)
{
    int rows = 0;
    for (const char *s = dlg.address; *s; s += address_line_length(s)) rows++;
    return rows;
}

/* A question wider than the window takes a second line: the bytes of its first one, up to the last space that
 * fits, or 0: it needs no second */
static int question_break(void)
{
    int room = W - 2 * EDGE, at = 0;
    if (gfx_text_width(GFX_BOLD, dlg.question) <= room) return 0;
    for (int i = 1; dlg.question[i]; i++)
        if (dlg.question[i] == ' ' && gfx_text_width_n(GFX_BOLD, dlg.question, i) <= room) at = i;
    return at;
}

static void layout(struct layout *l)
{
    int sw, sh;
    win_screen_size(&sw, &sh);
    l->err = !dlg.live && (dlg.wrong || wait_left());
    int lines = (dlg.detail[0][0] != 0) + (dlg.detail[1][0] != 0);
    int extra = lines * UI_DS_LINE_H + (dlg.repository ? GAP : 0);
    if (dlg.id[0]) extra += ROW_H;
    if (address_rows()) extra += ROW_H + (address_rows() - 1) * UI_DS_LINE_H;
    int serial = dlg.tail[0] ? ROW_H + GAP : 0;    /* the third field */
    int second = question_break() ? UI_DS_LINE_H : 0;
    int h = (l->err ? H_ERR : H) + extra + serial + second;
    if (dlg.live) h -= 2 * (ROW_H + GAP);          /* no name, no password */
    l->box = (struct rect){ (sw - W) / 2, (sh - h) / 2, W, h };
    l->question_y = l->box.y + UI_TITLE_H + PAD;
    int y = l->question_y + UI_DS_LINE_H + second + GAP + extra, fx = l->box.x + W - EDGE - FIELD_W;
    l->name = (struct rect){ fx, y + (ROW_H - UI_BTN_H) / 2, FIELD_W, UI_BTN_H };
    l->pw = (struct rect){ fx, l->name.y + ROW_H + GAP, FIELD_W, UI_BTN_H };
    l->serial = dlg.tail[0] ? (struct rect){ fx, l->pw.y + ROW_H + GAP, FIELD_W, UI_BTN_H } : (struct rect){ 0 };
    l->err_y = y + 2 * (ROW_H + GAP) + serial;
    if (dlg.live) {
        if (dlg.tail[0]) l->serial.y = l->name.y;
        l->name = l->pw = (struct rect){ 0 };
        l->err_y -= 2 * (ROW_H + GAP);
    }
    int by = l->box.y + l->box.h - EDGE - UI_BTN_H;
    int gw = gfx_text_width(GFX_SMALL, dlg.verb) + 2 * BTN_PAD, cw = gfx_text_width(GFX_SMALL, "Cancel") + 2 * BTN_PAD;
    l->go = (struct rect){ l->box.x + W - EDGE - gw, by, gw, UI_BTN_H };
    l->cancel = (struct rect){ l->go.x - GAP - cw, by, cw, UI_BTN_H };
}

static bool in_rect(const struct rect *r, int x, int y) { return x >= r->x && x < r->x + r->w && y >= r->y && y < r->y + r->h; }

static int hit(const struct layout *l, int x, int y)
{
    if (in_rect(&l->name, x, y)) return HIT_NAME;
    if (in_rect(&l->pw, x, y)) return HIT_PASSWORD;
    if (in_rect(&l->serial, x, y)) return HIT_SERIAL;
    if (in_rect(&l->cancel, x, y)) return HIT_CANCEL;
    return in_rect(&l->go, x, y) ? HIT_GO : HIT_NONE;
}

void admin_click(int x, int y)
{
    struct layout l;
    if (!admin_dialog_up()) return;
    layout(&l);
    switch (hit(&l, x, y)) {
    case HIT_NAME: dlg.field = F_NAME; break;
    case HIT_PASSWORD: dlg.field = F_PASSWORD; break;
    case HIT_SERIAL: dlg.field = F_SERIAL; break;
    case HIT_CANCEL: finish(SESSION_ADMIN_CANCELLED); return;
    case HIT_GO: submit(); break;
    default: break;
    }
    gui_redraw();
}

/* Once a second: a countdown that ran, or an asker that ended */
bool admin_tick(void)
{
    for (int i = 0; i < GRANTS; i++)                /* nothing is left behind by a program that ended */
        if (grants[i].action[0] && !task_alive(grants[i].task, grants[i].serial)) memset(&grants[i], 0, sizeof(grants[i]));
    if (!admin_dialog_up()) return false;
    if (!task_alive(dlg.want.task, dlg.want.serial)) {
        finish(SESSION_ADMIN_CANCELLED);
        dlg.open = false;
        return true;
    }
    int w = wait_left();
    bool changed = w != dlg.waited;
    dlg.waited = w;
    return changed;
}

#define DS(n) (dk ? UI_DS_DARK_##n : UI_DS_LIGHT_##n)

static void field(struct gfx_surface *s, const struct rect *r, const char *text, bool focus, bool bad, bool dk)
{
    uint32_t ring = DS(TEXT_PINK);
    gfx_rrect(s, r->x, r->y, r->w, r->h, UI_DS_RADIUS, DS(BG));
    gfx_rrect_border(s, r->x, r->y, r->w, r->h, UI_DS_RADIUS, focus ? 2 : UI_DS_BORDER,
                     bad ? UI_DS_RED : focus ? ring : DS(LINE));
    int ty = r->y + (r->h - gfx_font_height(GFX_SMALL)) / 2;
    int x = r->x + 1 + PAD, end = x + gfx_text(s, GFX_SMALL, x, ty, text, DS(TEXT));
    if (focus) gfx_fill(s, end + 1, r->y + 3, 1, r->h - 6, DS(TEXT));
}

static void button(struct gfx_surface *s, const struct rect *r, const char *label, uint32_t bg, uint32_t line, uint32_t fg)
{
    gfx_rrect(s, r->x, r->y, r->w, r->h, UI_DS_RADIUS, bg);
    gfx_rrect_border(s, r->x, r->y, r->w, r->h, UI_DS_RADIUS, UI_DS_BORDER, line);
    gfx_text(s, GFX_SMALL, r->x + (r->w - gfx_text_width(GFX_SMALL, label)) / 2, r->y + (r->h - gfx_font_height(GFX_SMALL)) / 2, label, fg);
}

void admin_draw(struct gfx_surface *s)
{
    struct layout l;
    char stars[FIELD_W / 7 + 1], err[24] = "Wrong password";
    if (!admin_dialog_up()) return;
    layout(&l);
    bool dk = setting_get_int("ui.dark", 0) != 0;
    uint32_t accent = 0xFF000000u | setting_accent_rgb();
    const struct rect *b = &l.box;

    /* every fill stays inside the rounded frame, so the dimmed screen shows at the four corners */
    gfx_rrect(s, b->x, b->y, b->w, b->h, UI_DS_WIN_RADIUS, DS(SURFACE));
    gfx_fill(s, b->x, b->y + UI_TITLE_H - 1, b->w, 1, DS(LINE));
    gfx_rrect(s, b->x, b->y + UI_TITLE_H, b->w, b->h - UI_TITLE_H, UI_DS_WIN_RADIUS, DS(BG));
    gfx_fill(s, b->x, b->y + UI_TITLE_H, b->w, UI_DS_WIN_RADIUS, DS(BG));
    static const uint32_t dots[3] = { UI_DS_TB_CLOSE, UI_DS_TB_MIN, UI_DS_TB_MAX };
    for (int i = 0; i < 3; i++)
        gfx_rrect(s, b->x + UI_TB_X + i * UI_TB_STEP, b->y + (UI_TITLE_H - UI_TB_DOT) / 2, UI_TB_DOT, UI_TB_DOT, UI_TB_DOT / 2, i == 2 ? DS(LINE) : dots[i]);           /* it cannot be maximized */
    const char *title = "Administrator";
    gfx_text(s, UI_FONT_BAR, b->x + (b->w - gfx_text_width(UI_FONT_BAR, title)) / 2,
             b->y + (UI_TITLE_H - gfx_font_height(UI_FONT_BAR)) / 2, title, DS(TEXT));
    gfx_rrect_border(s, b->x, b->y, b->w, b->h, UI_DS_WIN_RADIUS, UI_DS_BORDER, gui_accent_line());   /* as the active window */

    int by = (UI_BTN_H - gfx_font_height(GFX_BODY)) / 2;
    int cut = question_break(), second = cut ? UI_DS_LINE_H : 0;
    if (cut) {
        char first[sizeof(dlg.question)];
        memcpy(first, dlg.question, (size_t)cut);
        first[cut] = 0;
        gfx_text(s, GFX_BOLD, b->x + EDGE, l.question_y, first, DS(TEXT));
        gfx_text(s, GFX_BOLD, b->x + EDGE, l.question_y + second, dlg.question + cut + 1, DS(TEXT));
    } else gfx_text(s, GFX_BOLD, b->x + EDGE, l.question_y, dlg.question, DS(TEXT));
    for (int i = 0, y = l.question_y + UI_DS_LINE_H + second + (dlg.repository ? 2 : 0); i < 2; i++)
        if (dlg.detail[i][0]) {
            gfx_text(s, GFX_BODY, b->x + EDGE, y, dlg.detail[i], dlg.repository ? DS(DIM) : DS(TEXT));
            y += UI_DS_LINE_H;
        }
    if (dlg.address[0]) {               /* between the lines and the fields: rows of a label and its value */
        int top = l.name.y - (ROW_H - UI_BTN_H) / 2 - GAP - ROW_H - (address_rows() - 1) * UI_DS_LINE_H;
        int mid = (ROW_H - gfx_font_height(GFX_BODY)) / 2, right = b->x + W - EDGE;
        if (dlg.id[0]) {
            gfx_text(s, GFX_BODY, b->x + EDGE, top - ROW_H + mid, "ID", DS(TEXT));
            gfx_text(s, GFX_BODY, right - gfx_text_width(GFX_BODY, dlg.id), top - ROW_H + mid, dlg.id, DS(DIM));
        }
        gfx_text(s, GFX_BODY, b->x + EDGE, top + mid, "Address", DS(TEXT));
        int y = top + mid;
        for (const char *at = dlg.address; *at; y += UI_DS_LINE_H) {
            char part[ADDRESS_LINE + 1];
            int n = address_line_length(at);
            memcpy(part, at, (size_t)n);
            part[n] = 0;
            at += n;
            gfx_text(s, GFX_BODY, right - gfx_text_width(GFX_BODY, part), y, part, DS(DIM));
        }
    }
    int wait = 0;
    if (!dlg.live) {
        gfx_text(s, GFX_BODY, b->x + EDGE, l.name.y + by, "Administrator", DS(TEXT));
        gfx_text(s, GFX_BODY, b->x + EDGE, l.pw.y + by, "Password", DS(TEXT));
        field(s, &l.name, dlg.name, dlg.field == F_NAME && !dlg.busy, false, dk);
        int n = 0;
        for (int i = 0; i < dlg.pwlen && n < (int)sizeof(stars) - 3; i++) if ((dlg.pw[i] & 0xC0) != 0x80) stars[n++] = '*';
        stars[n] = 0;
        wait = wait_left();
        field(s, &l.pw, stars, dlg.field == F_PASSWORD && !dlg.busy, l.err, dk);
    }
    if (dlg.tail[0]) {
        char label[32];
        ksnprintf(label, sizeof(label), strcmp(dlg.tail, "none") ? "Serial ends in %s" : "No serial: type %s", dlg.tail);
        gfx_text(s, GFX_BODY, b->x + EDGE, l.serial.y + by, label, DS(TEXT));
        field(s, &l.serial, dlg.serial, dlg.field == F_SERIAL && !dlg.busy, false, dk);
    }
    if (l.err) {
        if (wait) ksnprintf(err, sizeof(err), "Wait %d s", wait);
        gfx_text(s, GFX_SMALL, b->x + W - EDGE - gfx_text_width(GFX_SMALL, err), l.err_y + (ERR_H - gfx_font_height(GFX_SMALL)) / 2,
                 err, DS(TEXT_RED));
    }
    button(s, &l.cancel, "Cancel", DS(SURFACE), DS(LINE), DS(TEXT));
    if (dlg.danger) button(s, &l.go, dlg.verb, DS(DANGER), DS(DANGER), DS(ON_DANGER));
    else button(s, &l.go, dlg.verb, accent, accent, DS(ON_ACCENT));
}
