/* session.h - the graphical session: login screen, lock screen, log out. See docs/ui/login-lock.md.
 *
 * The display server owns the session. While nobody is signed in, or while the session is locked, it
 * draws a shield over the whole screen (windows and the top bar are not drawn at all) and keeps every key
 * and pointer event to itself, so no app can read input or put a window above the shield.
 *
 *     session_lock();          // from a menu item, a shortcut, an idle timer, ...
 *     session_logout();        // close the user's apps and return to the login screen
 *
 * Both return at once and may be called from any task. */
#pragma once
#include <stdint.h>
#include "users.h"

enum { SESSION_NONE = 0,        /* nobody is signed in: the login screen is shown */
       SESSION_ACTIVE,          /* a user is signed in and the desktop is shown */
       SESSION_LOCKED };        /* a user is signed in, the lock screen is shown */

/* Who may call what, and when:
 *   session_state(), session_lock_count(), session_state_locks(), session_uid()
 *       plain reads of one value each: never sleep, take no lock, and may be called with interrupts masked
 *       (the sandbox does). session_state_locks() is the pair in one word.
 *   everything else in this header (session_user(), session_lock(), session_logout(), session_login(),
 *   session_verify(), session_change_password(), session_subscribe(), session_unsubscribe())
 *       takes the display server's lock and may sleep: task context only, interrupts on. session_login()
 *       and session_verify() also read the account files and take as long as a password hash. */
int session_state(void);
/* How often the screen was locked since boot. An app that holds secrets compares it after every wake-up and
 * wipes them when it has changed: it may have missed WIN_EV_SESSION, or slept through a lock and unlock. */
uint32_t session_lock_count(void);
uint64_t session_state_locks(void);     /* both in one consistent read: SESSION_STATE(), SESSION_LOCKS() of session_syscall.h */
int session_uid(void);                  /* uid of the signed-in user, or -1 */
int session_user(struct user *out);     /* the signed-in user (name, uid, gid, home); 0, or -1 when nobody is */
int session_lock(void);                 /* 0, or -1 when nobody is signed in */

/* The screen locks by itself after session.idle_lock_min minutes without input of a person (injected input does
 * not count; docs/ui/login-lock.md, "Idle lock"). A program that is watched without being touched, a film, holds
 * that off for one of its windows: the caller's own, or one of a direct child of it. It lasts until it is turned
 * off, the window is minimised or closed, or its program ends. It delays nothing but the idle lock. 0, or -1
 * (no such window of yours, or minimised). Processes: system apps only, not restricted ones. */
int session_idle_inhibit(int window, bool on);
int session_logout(void);               /* 0, or -1: nobody is signed in, or the caller is neither that user nor root */
/* Sign an ordinary user in without asking for the password (root only; for the console, scripts and tests).
 * root itself is refused: the desktop never runs as root.
 * autostart = 0 skips the programs of the setting session.autostart. 0, or -1. */
int session_login(const char *user, int autostart);

/* ---- hooks for the service manager (per-user services) ----
 * The service manager (kernel/init.c) provides them.
 *   svc_session_start(uid)  once per session, after a sign-in (screen or session_login()) when the state is
 *                           SESSION_ACTIVE and SESSION_EV_LOGIN was sent, before the autostart program
 *   svc_session_end(uid)    once per session, at log out, after SESSION_EV_LOGOUT and before any window is
 *                           asked to close or any task of the session is ended. A log out from the screen has
 *                           asked the apps before all this (docs/ui/lifecycle.md): most are gone by then
 * Neither is called at lock or unlock. Both are called without the display server's lock, start in the task
 * that signs in and end in the "session" task, and may block for a short time: the log out waits until
 * svc_session_end() returns, so it must return within 2 seconds. */
void svc_session_start(int uid);
void svc_session_end(int uid);
void svc_user_removed(int uid);     /* after an account was removed: forgets what was stored for it */

/* ---- checking the account password from an app ----
 * user_verify_password(user, password, USER_VERIFY_OTHER, wait_s) of include/users.h: the check, the count
 * of wrong attempts per account and the wait after them are described there. The three results are the
 * USER_VERIFY_ values. An account without a password never verifies: the answer is SESSION_PW_WRONG
 * whatever is supplied, the empty string included, and it counts as a failed attempt. Only the person at
 * the screen (and at the console) gets into such an account; no program can use "no password" as a
 * credential. */
enum { SESSION_PW_OK = 0, SESSION_PW_WRONG = -1, SESSION_PW_WAIT = -2 };
int session_verify(const char *user, const char *password, int *wait_s);

/* Change the password of the account the calling task runs as; 'user' must name that account. Nobody else's,
 * root included: changing another account needs an administrator's consent. old_password is checked by
 * user_verify_password(USER_VERIFY_OTHER), so wrong attempts are counted and delayed like any other. An
 * account without a password takes "" as old_password (what `passwd` does). The new password has
 * USER_PASSWORD_MIN to USER_PASSWORD_MAX bytes. */
enum { SESSION_PW_REFUSED = -3, SESSION_PW_INVALID = -4, SESSION_PW_FAILED = -5 };     /* besides SESSION_PW_* */
int session_change_password(const char *user, const char *old_password, const char *new_password, int *wait_s);

/* ---- an administrator's consent to one action ----
 * For what changes the system or another account. The program that wants it done calls
 *     session_admin_request("user-password", "guest")
 * which shows a dialog of the display server asking for an administrator's password; the program never sees
 * it. The code that acts then calls session_admin_use() with the same two names, in the same task (the
 * account calls of include/users.h do that themselves). The actions are those the dialog can word:
 * "user-add", "user-add-admin", "user-delete", "user-delete-data", "user-password", "user-name", "user-picture", "user-autologin", "user-promote", "user-demote", "update-install", "update-restart", "repo-add", "repo-signers", "repo-remove" (targets of a digest), "firewall" (target "rules"),
 * "codecs-install", "codecs-remove" (target "Media-codecs"),
 * "pkg-install", "pkg-remove" (target "<digest> <name>"),
 * "driver-install" (target "sha256:<64 hex of the module file> <version code> <driver>", and " <address>" behind it when it comes from an added repository), "driver-remove" (the driver),
 * "firmware-install" (target "sha256:<64 hex of the file> <name below /data/firmware>"),
 * "disk-erase", "disk-install" (target from disk_consent_target(), include/disks.h; the dialog words the disk from
 * the kernel's list, and session_admin_approve() refuses both).
 * A grant is good for SESSION_ADMIN_MS, once, and is dropped at lock, log out and sign-in. Blocks until the
 * dialog is answered; refused when the session is not active or a dialog is already open. */
#define SESSION_ADMIN_MS 60000
/* A target names an account (under USER_NAME_MAX bytes), except for installing an update: there it is
 * "sha256:" and the 64 lowercase hex digits of the image, the dialog shows the first 12 of them and the grant
 * holds the whole. For one system app the target goes on with " <version code> <name>" (version code 0: go back to
 * the copy of the system image), and the dialog names the app and its version. */
#define SESSION_ADMIN_UPDATE_INSTALL "update-install"
#define SESSION_ADMIN_DEVELOPER      "developer-on"     /* the Developer switch; the target is the user's name */
#define SESSION_ADMIN_TARGET_MAX     384     /* bytes of a target with its terminating 0 */
/* The targets of the "repo-" actions, which the dialog shows in words of its own. <name> is the repository's, last
 * because it may hold spaces; the digest of "repo-signers" is of the new signer keys, else of the repository's key:
 *   repo-add, repo-remove   "sha256:<64 hex> <address> <name>"
 *   repo-signers            "sha256:<64 hex> <repository id> <address> <name>"
 *   repo-install            "sha256:<64 hex> <app id> <version code> <library id or -> <address> <app name>"
 * The grant is bound to the whole text, and the kernel builds it again from what it is about to do, so a window
 * that named something else approves nothing. */
enum { SESSION_ADMIN_GRANTED = 0, SESSION_ADMIN_CANCELLED = 1, SESSION_ADMIN_REFUSED = 2 };
int session_admin_request(const char *action, const char *target);
int session_admin_use(const char *action, const char *target);      /* 1 once per grant, else 0 */
/* The same consent for a kernel task with a terminal of its own, which asks for the two itself (shell
 * commands). Never for a process. SESSION_PW_OK, _WRONG, _WAIT or _REFUSED. */
int session_admin_approve(const char *action, const char *target, const char *admin, const char *password, int *wait_s);

/* ---- session events, for system code that must react (wipe keys at lock, open a vault at login) ----
 *   SESSION_EV_LOGIN     after the session became active, before its autostart program is started
 *   SESSION_EV_LOCK      before the state becomes SESSION_LOCKED and before the lock screen is drawn
 *   SESSION_EV_UNLOCK    after the state is SESSION_ACTIVE again
 *   SESSION_EV_LOGOUT    before the state changes and before any app is asked to close
 *   SESSION_EV_PASSWORD  after an account password was changed (user_change_password); uid = that account
 *   SESSION_EV_USER_REMOVED  after an account was removed (user_delete); uid and name = that account. Its uid
 *                        is never given to another account, so data kept under it can be removed at leisure.
 *
 * key: for LOGIN, UNLOCK and PASSWORD, SESSION_KEY_LEN bytes derived from the password that was just typed
 * (never the password itself): PBKDF2-HMAC-SHA256(password, salt "c3os.session-key.v1" 0x00 <user name>,
 * SESSION_KEY_ITER rounds). The label keeps it unrelated to the hash in /etc/shadow, which has a random
 * salt. NULL when no password was involved (an account without password, session_login()).
 * old_key: PASSWORD only: the same derivation of the previous password, or NULL when it was not given
 * (root set the password of somebody else). Both buffers are valid only during the call and are wiped
 * when the last listener has returned: copy what you need, do not keep the pointers.
 * name: USER_REMOVED only (NULL otherwise): the account name, valid only during the call.
 * delete_secrets: USER_REMOVED only: 1 when whoever deleted the account asked for the user's stored secrets
 * (saved passwords, keys) to be deleted too, else 0. The account code deletes no app data itself.
 *
 * The callback runs synchronously in the task that causes the event, with the display server's lock
 * held: it must be short, must not block or wait, and may only touch memory
 * that outlives its app (statics). Only code of the read-only system image can subscribe; a listener is
 * dropped when the task that subscribed has ended. Up to SESSION_LISTENERS listeners. */
enum { SESSION_EV_LOGIN = 1, SESSION_EV_LOCK, SESSION_EV_UNLOCK, SESSION_EV_LOGOUT, SESSION_EV_PASSWORD,
       SESSION_EV_USER_REMOVED };
#define SESSION_LISTENERS 4
#define SESSION_KEY_LEN   32
#define SESSION_KEY_ITER  5000
struct session_event {
    int type;                   /* SESSION_EV_* */
    int uid;
    const uint8_t *key;         /* see above; may be NULL */
    const uint8_t *old_key;
    const char *name;           /* SESSION_EV_USER_REMOVED: the removed account, else NULL */
    int delete_secrets;         /* SESSION_EV_USER_REMOVED: 1 = also delete the user's stored secrets */
};
typedef void (*session_listener)(const struct session_event *ev, void *arg);
int  session_subscribe(session_listener fn, void *arg);     /* 0, or -1: table full, or not system code */
void session_unsubscribe(session_listener fn, void *arg);
