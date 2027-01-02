/* Accounts, login and permissions */
#include "kernel.h"
#include "shell.h"
#include "cmdio.h"
#include "vfs.h"
#include "pathbuf.h"
#include "users.h"
#include "pkg.h"
#include "proc.h"
#include "session.h"
#include "monocypher.h"         /* crypto_wipe(): a clear that the compiler does not remove */

#define USAGE (-2)

/* Buffer for a typed password: one byte more than the longest one, so that a longer entry is seen as too
 * long (and refused by kernel/users.c) instead of being cut to a password that happens to fit */
#define PW_BUF (USER_PASSWORD_MAX + 2)

/* Read a password without echo. It is read straight into buf (no other copy exists, and it never enters the
 * history). The caller wipes buf with crypto_wipe() on every way out, also when this returns -1: a prompt
 * left with Ctrl-C still holds what was typed. */
static int ask_password(struct tty *t, const char *prompt, char *buf, int max)
{
    struct tty *term = t->term;
    tputs(term, prompt);
    return shell_read_line(term, buf, max, false);
}

/* Ask on the terminal for an administrator and the password; the consent covers exactly this action on this target,
 * for this task. False when it was not given (the reason has been printed). */
bool shell_ask_admin(struct tty *t, const char *action, const char *target)
{
    char admin[USER_NAME_MAX], pw[PW_BUF];
    struct user me;
    int wait = 0;
    tputs(t->term, "Administrator: ");
    if (shell_read_line(t->term, admin, sizeof(admin), true) < 0) return false;
    if (!admin[0] && !user_by_uid(current_task->uid, &me)) strlcpy(admin, me.name, sizeof(admin));
    int r = ask_password(t, "Administrator's password: ", pw, sizeof(pw));
    r = r < 0 ? SESSION_PW_REFUSED : session_admin_approve(action, target, admin, pw, &wait);
    crypto_wipe(pw, sizeof(pw));
    if (r == SESSION_PW_WAIT) tprintf(t, "Too many wrong passwords, try again in %d s\n", wait);
    else if (r) tputs(t, "Authentication failure\n");
    return r == SESSION_PW_OK;
}

/* Who may change accounts is decided in kernel/users.c. The kernel's root may do anything; everybody else
 * is asked here for an administrator, whose consent covers exactly this action on this name. False when the
 * consent was not given. */
static bool consent(struct tty *t, const char *action, const char *target)
{
    return current_task->uid == 0 || shell_ask_admin(t, action, target);
}

static void become(const struct user *u)
{
    current_task->uid = u->uid;
    current_task->gid = u->gid;
}

/* Ask for a name and password on the terminal. True when the login succeeded. */
static bool login(struct tty *t)
{
    char name[USER_NAME_MAX], pw[PW_BUF];
    struct user u;
    tputs(t, "\nmeoos login: ");
    if (shell_read_line(t, name, sizeof(name), true) <= 0) return false;
    int state = user_password_state(name);
    bool ok = state == PW_EMPTY;
    if (!ok) {
        if (ask_password(t, "Password: ", pw, sizeof(pw)) < 0) { crypto_wipe(pw, sizeof(pw)); return false; }
        ok = state == PW_OK && user_check_password(name, pw) == PW_OK;
        if (state != PW_OK) user_check_dummy(pw);       /* unknown or locked: take as long as a wrong password */
        crypto_wipe(pw, sizeof(pw));
    }
    if (!ok || user_by_name(name, &u)) {
        task_sleep(1500);
        tputs(t, "Login incorrect\n");
        return false;
    }
    become(&u);
    if (state == PW_EMPTY) tprintf(t, "Warning: %s has no password. Set one with 'passwd'.\n", name);
    return true;
}

/* The task in which this getty serves the system console. Recorded here, by the getty code itself,
 * so that "is the console being served?" does not depend on what a task is called (the name
 * changes with login and logout, and any task can carry it). A second getty on the console does
 * not take the record from one that is still running. */
static int console_id = -1;
static uint32_t console_serial;

bool console_service_task(int *id, uint32_t *serial)
{
    if (console_id < 0 || !task_alive(console_id, console_serial)) return false;
    *id = console_id;
    *serial = console_serial;
    return true;
}

/* getty: the login prompt on a terminal, then a shell; forever */
static int cmd_getty(struct tty *t, int argc, char **argv)
{
    if (t == &console_tty && (console_id < 0 || !task_alive(console_id, console_serial))) {
        console_id = current_task->id;
        console_serial = current_task->serial;
    }
    for (;;) {
        current_task->uid = 0;
        current_task->gid = 0;
        strlcpy(current_task->cwd, "/", sizeof(current_task->cwd));
        strlcpy(current_task->name, "getty", sizeof(current_task->name));
        if (!login(t)) continue;
        strlcpy(current_task->name, "sh", sizeof(current_task->name));
        shell_run(t, true);
        tputs(t, "logout\n");
    }
    return 0;
}

/* Stack a nested shell needs for what may be run in it ("passwd": about 6 KB from here) */
#define SU_STACK 6144

static int cmd_su(struct tty *t, int argc, char **argv)
{
    /* the new shell runs on this task's stack: refuse rather than overflow it */
    if ((uint8_t *)__builtin_frame_address(0) - current_task->stack < SU_STACK) {
        tputs(t, "su: too many shells inside each other\n");
        return -1;
    }
    struct user u;
    char pw[PW_BUF];
    PATH_BUF(saved_cwd);
    if (!saved_cwd) return -1;
    bool login_shell = argc > 1 && !strcmp(argv[1], "-");
    const char *name = argc > (login_shell ? 2 : 1) ? argv[argc - 1] : "root";
    if (argc > 3) return USAGE;
    if (user_by_name(name, &u)) { tprintf(t, "su: user %s does not exist\n", name); return -1; }
    if (current_task->uid != 0) {
        int state = user_password_state(name);
        /* An account without a password is open to whoever sits at the console (getty asks for nothing), but
         * not to other users: they may have come in over the network, where such an account cannot log in. */
        if (state == PW_EMPTY) {
            tprintf(t, "su: %s has no password yet; log in as %s on the console and run passwd\n", name, name);
            return -1;
        }
        int wait = 0, r = ask_password(t, "Password: ", pw, sizeof(pw));
        if (r >= 0) r = user_verify_password(name, pw, USER_VERIFY_OTHER, &wait);
        crypto_wipe(pw, sizeof(pw));
        if (r == USER_VERIFY_WAIT) { tprintf(t, "su: too many wrong passwords, try again in %d s\n", wait); return -1; }
        if (r == USER_VERIFY_WRONG) { tputs(t, "su: Authentication failure\n"); return -1; }
        if (r) return -1;
    }
    uint16_t uid = current_task->uid, gid = current_task->gid;
    strlcpy(saved_cwd, current_task->cwd, VPATH_MAX);
    become(&u);
    if (login_shell && vfs_chdir(u.home)) vfs_chdir("/");
    uint16_t dev = current_task->dev_uid;       /* another user's shell, root's too: no developer mark */
    current_task->dev_uid = 0;
    shell_run(t, false);
    current_task->dev_uid = dev;
    current_task->uid = uid;
    current_task->gid = gid;
    strlcpy(current_task->cwd, saved_cwd, sizeof(current_task->cwd));
    return 0;
}

static const char *account_error(int r)
{
    switch (r) {
    case UE_AUTH:        return "Authentication failure";
    case UE_WAIT:        return "too many wrong passwords, try again later";
    case UE_SIGNED_IN:   return "that user is signed in on the screen";
    case UE_LAST_ADMIN:  return "that is the only administrator";
    case UE_NO_PASSWORD: return "an administrator must have a password";
    default:             return vfs_strerror(r);
    }
}

static int cmd_passwd(struct tty *t, int argc, char **argv)
{
    struct user me, target;
    char old[PW_BUF], a[PW_BUF], b[PW_BUF];
    bool have_old = false;
    if (argc > 2) return USAGE;
    if (user_by_uid(current_task->uid, &me)) { tputs(t, "passwd: unknown user\n"); return -1; }
    const char *name = argc == 2 ? argv[1] : me.name;
    if (user_by_name(name, &target)) { tprintf(t, "passwd: user '%s' does not exist\n", name); return -1; }
    bool self = target.uid == current_task->uid;
    if (current_task->uid != 0) {
        if (!self && target.uid == 0) { tprintf(t, "passwd: You may not change the password for %s.\n", name); return -1; }
        /* the kernel refuses it (user_change_own_password): say so before a new password is asked for */
        if (self && user_password_state(name) == PW_LOCKED) {
            tputs(t, "passwd: the account is locked; an administrator must set the first password\n");
            return -1;
        }
        if (self && user_password_state(name) == PW_OK) {
            int wait = 0, v = ask_password(t, "Current password: ", old, sizeof(old));
            if (v >= 0) v = user_verify_password(name, old, USER_VERIFY_OTHER, &wait);
            have_old = v == USER_VERIFY_OK;         /* kept until the change, for user_change_password() */
            if (!have_old) crypto_wipe(old, sizeof(old));
            if (v == USER_VERIFY_WAIT) { tprintf(t, "passwd: too many wrong passwords, try again in %d s\n", wait); return -1; }
            if (v == USER_VERIFY_WRONG) { tputs(t, "passwd: Authentication failure\n"); return -1; }
            if (v) return -1;
        }
    }
    int r = -1;
    if (ask_password(t, "New password: ", a, sizeof(a)) < 0 || ask_password(t, "Retype new password: ", b, sizeof(b)) < 0) {
        crypto_wipe(old, sizeof(old));
        crypto_wipe(a, sizeof(a));
        crypto_wipe(b, sizeof(b));
        return -1;
    }
    if (strcmp(a, b)) tputs(t, "Sorry, passwords do not match.\n");
    else if (strlen(a) < USER_PASSWORD_MIN) tprintf(t, "passwd: the password must have at least %d characters\n", USER_PASSWORD_MIN);
    else if (strlen(a) > USER_PASSWORD_MAX) tprintf(t, "passwd: the password is too long (%d bytes at most)\n", USER_PASSWORD_MAX);
    else {
        /* one's own: the old password, "" when there was none; another's: an administrator */
        const char *prev = current_task->uid == 0 ? (have_old ? old : NULL) : self ? (have_old ? old : "") : NULL;
        if (!self && !consent(t, "user-password", name)) r = -1;
        else {
            r = user_change_password(name, prev, a);
            if (r) tprintf(t, "passwd: %s\n", account_error(r));
            else tputs(t, "passwd: password updated successfully\n");
        }
    }
    crypto_wipe(old, sizeof(old));
    crypto_wipe(a, sizeof(a));
    crypto_wipe(b, sizeof(b));
    return r;
}

static int cmd_useradd(struct tty *t, int argc, char **argv)
{
    struct user u;
    if (argc != 2) return USAGE;
    if (!consent(t, "user-add", argv[1])) return -1;
    int r = user_add(argv[1], &u);
    if (r == VE_EXIST) { tprintf(t, "useradd: user '%s' already exists\n", argv[1]); return -1; }
    if (r == VE_INVAL) { tputs(t, "useradd: invalid user name (use a-z, 0-9, _ and -, starting with a letter)\n"); return -1; }
    if (r) { tprintf(t, "useradd: %s\n", vfs_strerror(r)); return -1; }
    tprintf(t, "Created user %s (uid %u) with home %s. The account is locked until you run: passwd %s\n",
            u.name, (unsigned)u.uid, u.home, u.name);
    return 0;
}

static int cmd_userdel(struct tty *t, int argc, char **argv)
{
    bool secrets = argc == 3 && !strcmp(argv[1], "--delete-secrets");
    if (argc != 2 && !secrets) return USAGE;
    const char *name = argv[argc - 1];
    struct user u;
    if (user_by_name(name, &u)) { tprintf(t, "userdel: user '%s' does not exist\n", name); return -1; }
    if (u.uid == 0) { tputs(t, "userdel: root cannot be removed\n"); return -1; }
    if (u.uid == current_task->uid) { tputs(t, "userdel: you cannot remove your own account\n"); return -1; }
    if (!consent(t, secrets ? "user-delete-data" : "user-delete", name)) return -1;
    int r = user_delete(name, secrets);
    if (r) { tprintf(t, "userdel: %s\n", account_error(r)); return -1; }
    tprintf(t, "Removed user %s. The home directory was kept; remove it with: rm -r /home/%s\n", name, name);
    return 0;
}

static int cmd_admin(struct tty *t, int argc, char **argv)
{
    struct user u;
    if (argc == 1) {                                /* the list: root and every member of the group */
        tputs(t, "root");
        for (int i = 0; !user_at(i, &u); i++) if (u.uid && user_is_admin(u.uid)) tprintf(t, " %s", u.name);
        tputs(t, "\n");
        return 0;
    }
    bool on = !strcmp(argv[1], "add");
    if (argc != 3 || (!on && strcmp(argv[1], "remove"))) return USAGE;
    if (user_by_name(argv[2], &u)) { tprintf(t, "admin: user '%s' does not exist\n", argv[2]); return -1; }
    if (u.uid == 0 && !on) { tputs(t, "admin: root is always an administrator\n"); return -1; }
    if (!consent(t, on ? "user-promote" : "user-demote", argv[2])) return -1;
    int r = user_set_admin(argv[2], on);
    if (r) { tprintf(t, "admin: %s\n", account_error(r)); return -1; }
    return 0;
}

static int cmd_id(struct tty *t, int argc, char **argv)
{
    struct user u;
    if (argc > 2) return USAGE;
    int r = argc == 2 ? user_by_name(argv[1], &u) : user_by_uid(current_task->uid, &u);
    if (r) { tprintf(t, "id: '%s': no such user\n", argc == 2 ? argv[1] : "?"); return -1; }
    tprintf(t, "uid=%u(%s) gid=%u(%s) groups=%u(%s)\n", (unsigned)u.uid, u.name, (unsigned)u.gid, u.name,
            (unsigned)u.gid, u.name);
    return 0;
}

static int cmd_whoami(struct tty *t, int argc, char **argv)
{
    struct user u;
    if (user_by_uid(current_task->uid, &u)) tprintf(t, "%u\n", (unsigned)current_task->uid);
    else tprintf(t, "%s\n", u.name);
    return 0;
}

/* ---- chmod and chown ---- */
struct change {
    struct tty *t;
    const char *cmd;
    int mode;                           /* chmod: the new mode; -1: chown */
    uint16_t uid, gid;
};

static int change_one(const struct change *c, const char *path)
{
    PATH_BUF(abs);
    if (!abs) return cmd_perr(c->t, c->cmd, path, VE_NOMEM);
    int r = sh_path(path, true, abs);
    if (!r) r = c->mode >= 0 ? vfs_chmod(abs, (uint16_t)c->mode) : vfs_chown(abs, c->uid, c->gid);
    return r ? cmd_perr(c->t, c->cmd, path, r) : 0;
}

/* -R: change a file, or a directory and everything in it. 'path' is a VPATH_MAX buffer that is extended and
 * restored in place. Only what a directory lists as a directory is entered, and only files and directories are
 * changed: anything else (a device; a symbolic link, should the file system get them) is left alone, so nothing
 * outside the tree is reached through an entry. A failure does not stop the walk. Returns 0, 1 or ST_INTR. */
static int change_tree(const struct change *c, char *path, int type, int depth)
{
    if (type == VT_FILE) return change_one(c, path);
    if (type != VT_DIR) return 0;
    /* A directory first, if the new mode lets its owner in (it may not be readable yet), else after what is in it
     * (it may no longer be) */
    bool before = c->mode < 0 || (c->mode & 0500) == 0500;
    int rc = before ? change_one(c, path) : 0, r = 0, fd = -1;
    struct vdirent de;
    if (depth >= WALK_DEPTH) {
        cmd_err(c->t, "%s: %s: directories nested too deeply (max %d)", c->cmd, path, WALK_DEPTH);
        rc = 1;
    } else if ((fd = sh_opendir(path)) < 0) {
        rc = cmd_perr(c->t, c->cmd, path, fd);
    }
    size_t len = strlen(path);
    while (fd >= 0 && rc != ST_INTR && (r = vfs_readdir(fd, &de)) > 0) {
        if (!strcmp(de.name, ".") || !strcmp(de.name, "..")) continue;
        if (cmd_interrupted(c->t)) { rc = ST_INTR; break; }
        if (len + 1 + strlen(de.name) >= VPATH_MAX) {
            cmd_err(c->t, "%s: %s/%s: %s", c->cmd, path, de.name, vfs_strerror(VE_NAMETOOLONG));
            rc = 1;
            continue;
        }
        path[len] = '/';
        strcpy(path + len + 1, de.name);
        r = change_tree(c, path, de.type, depth + 1);
        if (r) rc = r;
        path[len] = 0;
    }
    if (fd >= 0) {
        if (r < 0) rc = cmd_perr(c->t, c->cmd, path, r);
        vfs_close(fd);
    }
    if (!before && rc != ST_INTR && change_one(c, path)) rc = 1;
    return rc;
}

/* The paths of a chmod or chown, each with its whole tree when 'recursive' */
static int change_paths(const struct change *c, bool recursive, int argc, char **argv)
{
    int rc = 0;
    for (int i = 0; i < argc && rc != ST_INTR; i++) {
        int r;
        if (recursive) {
            PATH_BUF(path);
            PATH_BUF(abs);
            struct vstat st;
            if (!path || !abs) return 1;
            r = sh_path(argv[i], true, abs);    /* a link that is named is followed, one in the tree is not */
            if (!r && !strcmp(abs, "/")) r = VE_ACCES;              /* as rm -r: never the whole system */
            if (!r) r = vfs_stat(abs, &st);
            if (!r) strlcpy(path, abs, VPATH_MAX);
            if (r) r = cmd_perr(c->t, c->cmd, argv[i], r);
            else {
                r = change_tree(c, path, st.type, 0);
            }
        } else {
            r = change_one(c, argv[i]);
        }
        if (r) rc = r == ST_INTR ? r : 1;
    }
    return rc;
}

static bool recursive_flag(const char *arg) { return !strcmp(arg, "-R") || !strcmp(arg, "-r"); }

static int cmd_chmod(struct tty *t, int argc, char **argv)
{
    uint32_t mode = 0;
    bool recursive = argc > 1 && recursive_flag(argv[1]);
    int first = recursive ? 2 : 1;
    if (argc - first < 2) return USAGE;
    for (const char *p = argv[first]; *p; p++) {
        if (*p < '0' || *p > '7' || p - argv[first] > 3) { tputs(t, "chmod: the mode must be octal, for example 644 or 1777\n"); return -1; }
        mode = mode * 8 + (uint32_t)(*p - '0');
    }
    struct change c = { t, "chmod", (int)mode, 0, 0 };
    return change_paths(&c, recursive, argc - first - 1, argv + first + 1);
}

static int cmd_chown(struct tty *t, int argc, char **argv)
{
    struct user owner, group;
    char spec[2 * USER_NAME_MAX];
    bool recursive = argc > 1 && recursive_flag(argv[1]);
    int first = recursive ? 2 : 1;
    if (argc - first < 2) return USAGE;
    strlcpy(spec, argv[first], sizeof(spec));
    char *colon = strchr(spec, ':');
    if (colon) *colon++ = 0;
    if (user_by_name(spec, &owner)) { tprintf(t, "chown: invalid user: '%s'\n", spec); return -1; }
    group = owner;
    if (colon && user_by_name(colon, &group)) { tprintf(t, "chown: invalid group: '%s'\n", colon); return -1; }
    struct change c = { t, "chown", -1, owner.uid, group.gid };
    return change_paths(&c, recursive, argc - first - 1, argv + first + 1);
}

/* Provided by the process layer (proc/exec.c); an architecture without user processes has no programs */
__attribute__((weak)) bool proc_resolve(const char *name, char *path, int max) { return false; }

static int cmd_which(struct tty *t, int argc, char **argv)
{
    int rc = 0;
    if (argc < 2) return USAGE;
    for (int i = 1; i < argc; i++) {
        PATH_BUF(path);
        if (!path) return 1;
        if (shell_is_builtin(argv[i])) tprintf(t, "%s: shell builtin\n", argv[i]);     /* the shell looks in this order */
        else if (shell_find_cmd(argv[i])) tprintf(t, "/bin/%s\n", argv[i]);
        /* then a program: a system app (also under an alias) or an installed app */
        else if (!proc_resolve(argv[i], path, VPATH_MAX)) rc = 1;
        /* a system app under the name asked for: one program answers to several and goes by the one it is run as */
        else if (!strncmp(path, "/system/apps/", 13)) tprintf(t, "/system/apps/%s\n", path_basename(argv[i]));
        else tprintf(t, "%s\n", path);
    }
    return rc;
}

/* "sh" is a builtin of the interpreter (shell/sh_interp.c bi_sh); this entry only makes it show up in help and which */
static int cmd_sh(struct tty *t, int argc, char **argv)
{
    return USAGE;
}

const struct cmd user_cmds[] = {
    { "id",      "[user]",            "show user and group IDs", cmd_id, 0 },
    { "whoami",  "",                  "current user name", cmd_whoami, 0 },
    { "su",      "[-] [user]",        "become another user (default root); - also goes home", cmd_su, 0, SHELL_STACK },
    { "passwd",  "[user]",            "change a password", cmd_passwd, 0 },
    { "useradd", "<name>",            "create a user with a home directory", cmd_useradd, 0 },
    { "userdel", "[--delete-secrets] <name>", "remove a user (--delete-secrets: also the passwords and keys apps saved for them)", cmd_userdel, 0 },
    { "admin",   "[add | remove <user>]", "list the administrators, add one or remove one", cmd_admin, 0 },
    { "chmod",   "[-R] <octal> <path...>", "change permissions", cmd_chmod, 0 },
    { "chown",   "[-R] <user>[:<group>] <path...>", "change the owner", cmd_chown, CMD_ROOT },
    { "which",   "<command...>",      "locate a command", cmd_which, 0 },
    { "sh",      "file [args] | -c cmds",  "run a script (or commands) in a shell of its own; see docs/system/shell.md", cmd_sh, 0 },
    { "getty",   "",                  "login prompt on the terminal (started by init)", cmd_getty, CMD_ROOT, SHELL_STACK },
    { NULL, NULL, NULL, NULL, 0 }
};
