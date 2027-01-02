/* User accounts, stored Unix-style in /etc/passwd, /etc/shadow and /etc/group */
#pragma once
#include "kernel.h"

#define USER_NAME_MAX 24
#define USER_FULL_NAME_MAX 48      /* bytes of a person's name, without the terminating 0 */

struct user {
    char name[USER_NAME_MAX];
    uint16_t uid, gid;
    char home[48];
};

enum { PW_OK = 0, PW_WRONG = -1, PW_EMPTY = -2, PW_LOCKED = -3, PW_NOUSER = -4 };
/* Errors of the account calls below, next to the VE_* codes of vfs.h */
enum { UE_AUTH = -200,          /* the current password is wrong */
       UE_WAIT = -201,          /* too many wrong passwords: try again later */
       UE_SIGNED_IN = -202,     /* the account is signed in on the screen */
       UE_LAST_ADMIN = -203,    /* the only administrator, while there are other accounts */
       UE_NO_PASSWORD = -204 }; /* an administrator must have a password */

/* ---- who may change accounts: checked in these functions, for every caller ----
 * Administrators are root and the members of the group "admin" (gid 10) in /etc/group. An account without a
 * password cannot be one. Two kinds of caller:
 *   - a kernel task with uid 0 (serial console, ssh root, services) may do everything;
 *   - everybody else, every process included whatever it runs as, needs an administrator's consent to the
 *     exact action on the exact name (user_consent_hook, include/session.h: session_admin_request()), and
 *     may without it only change its own password by giving the current one.
 * Nobody but the kernel's root changes root's password. The consent actions are "user-add", "user-delete",
 * "user-delete-data", "user-password", "user-promote" and "user-demote". */
bool user_is_admin(uint16_t uid);
/* Add an account to the administrators or take it out. 0, VE_NOENT, VE_ACCES, UE_NO_PASSWORD (adding),
 * UE_LAST_ADMIN (removing) or another VE_* error. */
int  user_set_admin(const char *name, bool on);
extern int (*user_consent_hook)(const char *action, const char *target);    /* non-zero: approved, used up */
/* The person's name of an account (the fifth field of /etc/passwd). One's own needs no consent, another's
 * "user-name". 0, VE_INVAL (':', a control character, too long), VE_ACCES, VE_NOENT or another VE_* error. */
int  user_set_full_name(const char *name, const char *full);
/* Automatic login, at most one account, kept in /etc/autologin. Turning it on or off always needs the consent
 * "user-autologin" (or the kernel's root); never root or a locked account. user_autologin(): the account to
 * sign in at boot, or VE_NOENT (none set, or it is gone or locked). */
int  user_set_autologin(const char *name, bool on);
int  user_autologin(struct user *u);
/* The account's picture (include/avatar.h): 0 the initial, a built-in one, or AVATAR_OWN. One's own needs no
 * consent, another's "user-picture". The number is kept in /etc/avatars, readable before anybody signs in. */
int  user_picture(const char *name);
int  user_set_picture(const char *name, int id);
/* Make AVATAR_LARGE x AVATAR_LARGE pixels (0xAARRGGBB, made opaque) the account's own picture, under the same
 * consent. They are kept in /etc/avatar.<name>; the kernel never sees the image file they were made from.
 * user_picture_image() reads them back: 0, or an error when there is none or the file is not that size. */
int  user_set_picture_image(const char *name, const uint32_t *pixels);
int  user_picture_image(const char *name, uint32_t *pixels);
/* A sign-in at the screen, into /etc/lastlog (readable by all, written here only). */
void user_record_login(const char *name, uint32_t when);
/* No ordinary account (uid 1000 and up) can sign in and none is an administrator: the screen then asks for
 * the first account to be created. */
bool user_setup_needed(void);
/* May a new account be called this? a-z, 0-9, _ and -, starting with a letter; not "root" or "admin". */
bool user_name_valid(const char *name);

/* The longest password, in bytes of UTF-8 without the terminating 0. The one limit for every place that
 * sets, types or checks a password (kernel, login and lock screen, console, ssh, apps): a password that can
 * be set can be typed everywhere. Buffers that hold one are USER_PASSWORD_MAX + 1 bytes. */
#define USER_PASSWORD_MAX 63
#define USER_PASSWORD_MIN 6       /* bytes; asked of a password a user chooses (passwd, apps), not of root's scripts */

void users_init(void);
int  user_by_name(const char *name, struct user *u);    /* 0 or VE_NOENT */
int  user_by_uid(uint16_t uid, struct user *u);
int  user_at(int index, struct user *u);                /* the index-th account (0-based); VE_NOENT past the end */
/* Create an account (locked until a password is set) with its home. The uid is the lowest one that no
 * account ever had: uids are not reused after user_del() (counter in /etc/nextuid, see docs/ui/login-lock.md).
 * 0, VE_ACCES (not allowed), VE_EXIST, VE_INVAL (name), VE_NOSPC (no uid left, or the disk is full), or
 * another VE_* error. */
int  user_add(const char *name, struct user *out);
/* A complete account under one consent ("user-add", or "user-add-admin"): added, its password set and, if
 * admin, in the administrators' group. 0 or an error of user_add() / user_change_password(). */
int  user_create(const char *name, const char *password, bool admin);
/* Make sure the home folder of a user exists, with Documents, Downloads, Desktop, Music, Pictures and Videos
 * inside. Only creates what is missing (owner = the user, mode 0700); whatever exists is left exactly as it
 * is. Returns 0 when the home and all of them are directories afterwards, else a mask of the entries that are not (USER_HOME_*): the path is
 * something else than a directory, or it could not be created (read-only or full disk).
 * It runs as root inside a folder the user owns. Today's file system has no symbolic links, so a path cannot
 * lead elsewhere, and only folders this call has just created are given to the user (nothing that existed
 * is chown'ed or chmod'ed). A file system with links needs a no-follow check here first. */
enum { USER_HOME_ROOT = 1, USER_HOME_DOCUMENTS = 2, USER_HOME_DOWNLOADS = 4, USER_HOME_DESKTOP = 8,
       USER_HOME_MUSIC = 16, USER_HOME_PICTURES = 32, USER_HOME_VIDEOS = 64 };
int  user_home_ensure(const struct user *u);
/* Remove an account from /etc/passwd, /etc/shadow and /etc/group. The home folder and whatever apps stored
 * for the user are left alone; user_removed_hook is called afterwards so that system apps can clean up
 * (gui/session.c turns it into SESSION_EV_USER_REMOVED). delete_secrets is true only when the person
 * deleting the account asked for the user's stored secrets to be deleted as well: it is passed on to the
 * hook, and when true user_secrets_remove(uid) is called once, after the hook.
 * user_del(name) is user_delete(name, false).
 * Never root, never the caller's own account, nor the one signed in on the screen (UE_SIGNED_IN), nor the
 * last administrator (UE_LAST_ADMIN). 0, VE_NOENT, VE_ACCES (not allowed), or another VE_* error. */
int  user_delete(const char *name, bool delete_secrets);
int  user_del(const char *name);
extern void (*user_removed_hook)(const struct user *u, bool delete_secrets);
/* Delete the secrets kept for this uid (saved passwords, keys): defined by the code that stores them
 * (lib/keyapp_sys.c). Called in the task that deletes the account, after the account is gone. */
void user_secrets_remove(int uid);
int  user_password_state(const char *name);             /* PW_OK (has one), PW_EMPTY, PW_LOCKED, PW_NOUSER */
/* PW_OK or PW_WRONG for an account that has a password, else its state. A password longer than
 * USER_PASSWORD_MAX is wrong without being hashed. The bare check without any wait: only for callers that
 * limit attempts themselves (sshd per address, the serial login); everything else calls
 * user_verify_password(). */
int  user_check_password(const char *name, const char *password);
void user_check_dummy(const char *password);   /* same cost as a real check, for names that do not exist */
/* user_change_password(name, NULL, password) without telling user_password_hook */
int  user_set_password(const char *name, const char *password);
/* ---- the password check for everything but ssh and the serial login ----
 * Is this the password of the account? With the wait after wrong attempts inside the call, so that no
 * caller can leave it out and nobody gets around it by asking through another caller:
 *   USER_VERIFY_OK     it is; the count of this account and source starts again at 0
 *   USER_VERIFY_WRONG  it is not (or the account has no password, is locked, or does not exist: the same
 *                      answer after the same work, so the reply does not tell which names exist)
 *   USER_VERIFY_WAIT   nothing was checked: too many wrong attempts, or a check of this source is running
 * wait_s (may be NULL) gets the seconds until the next attempt is allowed, 0 after USER_VERIFY_OK.
 * Wrong attempts are counted per account name and per source: 1 s of waiting after the first two in a row,
 * then 5, 10, 20, 40 and 60 s (never more); they are forgotten 15 minutes after the last one, and a restart
 * clears them. Sources: USER_VERIFY_SCREEN is the login and lock screen and nothing else;
 * USER_VERIFY_OTHER is every other caller (session_verify(), su, passwd, apps). They are counted apart so
 * that a program failing on purpose cannot make the person at the screen wait.
 * The table is small (USER_VERIFY_SLOTS names per source). A name that finds no place there is counted in
 * one shared place per source; a place is given to another name only when its attempts are forgotten.
 * Takes as long as the hash, in the calling task. The caller wipes its own copy of the password. */
enum { USER_VERIFY_OK = 0, USER_VERIFY_WRONG = -1, USER_VERIFY_WAIT = -2 };
enum { USER_VERIFY_SCREEN = 0, USER_VERIFY_OTHER = 1, USER_VERIFY_SOURCES };
#define USER_VERIFY_SLOTS 8
int  user_verify_password(const char *name, const char *password, int source, int *wait_s);
int  user_verify_wait(const char *name, int source);    /* seconds this name has to wait now, 0 = none */

/* Set a new password ("" removes it, never an administrator's) and report the change to user_password_hook.
 * old_password is the current one when the caller has it, else NULL. The kernel's root may set any; others
 * their own with old_password (checked here), or another account's (not root's) with an administrator's
 * consent. Passwords not set by the kernel's root have USER_PASSWORD_MIN bytes at least.
 * 0, VE_NOENT, VE_ACCES, VE_INVAL (length), UE_AUTH, UE_WAIT, UE_NO_PASSWORD or another VE_* error. */
int  user_change_password(const char *name, const char *old_password, const char *new_password);
/* The caller's own account only: the old password is checked with the shared wait (wait_s), or must be ""
 * for an account that has none. */
int  user_change_own_password(const char *name, const char *old_password, const char *new_password, int *wait_s);
extern void (*user_password_hook)(const char *name, const char *old_password, const char *new_password);
