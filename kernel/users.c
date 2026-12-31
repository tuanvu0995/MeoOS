/* User database in /etc/passwd, /etc/shadow and /etc/group; /etc/nextuid keeps uids from being reused.
 * Passwords are stored as "$p5$<iterations>$<salt hex>$<PBKDF2-HMAC-SHA256 hex>".
 * In /etc/shadow an empty field means "no password needed" and "!" means "locked". */
#include "users.h"
#include "clock.h"
#include "monocypher.h"     /* crypto_wipe(): zeroing that the compiler may not drop */
#include "vfs.h"
#include "pathbuf.h"
#include "sha256.h"
#include "ksync.h"
#include "session.h"
#include "avatar.h"

#define DB_MAX      4096
#define PW_ITER     5000        /* est. 0.7-1.5 s at 80 MHz (not measured on hardware); old hashes keep working */
#define FIRST_UID   1000
#define LAST_UID    65533       /* 65534 and 65535 stay free ("nobody", "no user") */
#define NEXT_UID_PATH "/etc/nextuid"    /* one decimal number: the lowest uid never given to an account */
#define ADMIN_GROUP "admin"             /* the group of the administrators in /etc/group: "admin:x:10:<name>,..." */
#define ADMIN_KEY   "admin:x:10"    /* how its line starts: an old account named "admin" has a group of that name too */
#define GROUP_LINE  300                 /* bytes of the admin group's line */
#define AUTOLOGIN_PATH "/etc/autologin" /* one line: the account signed in at boot, or empty */
#define LASTLOG_PATH   "/etc/lastlog"   /* "<name>:<seconds>" for each account that signed in at the screen */
#define AVATARS_PATH   "/etc/avatars"   /* "<name>:<picture number>" for each account that chose a picture */
#define AVATAR_IMAGE   "/etc/avatar.%s" /* an account's own picture: AVATAR_OWN_BYTES of pixels */

/* ---- locking ----
 * db_lock is held across every read-change-write of the account files (/etc/passwd, /etc/shadow, /etc/group,
 * NEXT_UID_PATH): two tasks that change accounts at the same time would otherwise lose one of the changes or
 * hand out one uid twice. Rules:
 *   - It is taken before the file system's own lock (the VFS calls are made while it is held), never the
 *     other way round, never with interrupts masked, and never together with the display server's lock.
 *   - Nothing slow is done under it: a password is hashed first, then the lock is taken and the account is
 *     looked up again (it may be gone, or another one with the same name) before the file is written.
 *   - No hook or listener is called while it is held (user_removed_hook, user_password_hook,
 *     user_secrets_remove).
 * Every file is replaced by writing "<file>.new" and renaming it (write_db with VO_TRUNC, replace_line), so a
 * power cut leaves the old file or the new one, whole. Readers take the lock too (read_db): the file system
 * may reuse the blocks of a replaced file while another task still has the old one open. An operation on
 * several files stops in a usable state wherever it is cut off; the order is explained at user_add() and
 * user_delete(). */
static struct rmutex db_lock = RMUTEX_INIT;

/* Without a display server nobody is signed in on a screen (gui/session.c has the real one) */
__attribute__((weak)) int session_uid(void) { return -1; }

/* The database files belong to root; act as root while touching them (like a setuid helper) */
static uint16_t become_root(void) { uint16_t u = current_task->uid; current_task->uid = 0; return u; }
static void     restore_uid(uint16_t u) { current_task->uid = u; }

/* The whole file as a string the caller frees; "" for a file that does not exist. NULL when it could not be
 * read (no memory, no free descriptor, a disk error): a rewrite from "" would then drop every account. */
static char *read_db(const char *path)
{
    char *buf = kmalloc(DB_MAX);
    if (!buf) return NULL;
    /* Without a file system on the disk (none, or one that was left alone because it is not ours) there
     * are no account files. The console still has to let somebody in to repair that, so root exists
     * without a password; sshd refuses accounts without a password, so this opens nothing on the network. */
    if (!vfs_mounted()) {
        strlcpy(buf, !strcmp(path, "/etc/passwd") ? "root:x:0:0:root:/:/bin/sh\n" : !strcmp(path, "/etc/shadow") ? "root:\n" : "", DB_MAX);
        return buf;
    }
    rmutex_lock(&db_lock);
    int n = 0, fd = vfs_open(path, VO_READ);
    if (fd >= 0) {
        n = vfs_read(fd, buf, DB_MAX - 1);
        vfs_close(fd);
    } else if (fd != VE_NOENT) {
        n = fd;
    }
    rmutex_unlock(&db_lock);
    if (n < 0) { kfree(buf); return NULL; }
    buf[n] = 0;
    return buf;
}

/* Replace or append to a database file. A rewrite (VO_TRUNC) goes through a temporary file and a rename, so a
 * full disk or a power cut leaves the old file intact: a half-written /etc/shadow could lose accounts or,
 * if cut right after "root:", leave root without a password. */
static int write_db(const char *path, const char *text, int flags, uint16_t mode)
{
    PATH_BUF(tmp);
    if (!tmp) return VE_NOMEM;
    bool atomic = (flags & VO_TRUNC) && !vfs_stat(path, &(struct vstat){ 0 });
    if (atomic) ksnprintf(tmp, VPATH_MAX, "%s.new", path); else strlcpy(tmp, path, VPATH_MAX);
    int fd = vfs_create(tmp, VO_WRITE | VO_CREAT | flags, mode);
    if (fd < 0) return fd;
    vfs_chmod(tmp, mode);                   /* before the secrets go in: a file left there keeps its old mode */
    uint32_t len = (uint32_t)strlen(text);
    int r = vfs_write(fd, text, len);
    int c = vfs_close(fd);
    if (r >= 0 && r != (int)len) r = VE_NOSPC;
    if (r >= 0 && c < 0) r = c;
    if (r < 0) { if (atomic) vfs_remove(tmp); return r; }
    if (atomic) {
        r = vfs_rename(tmp, path);
        if (r < 0) { vfs_remove(tmp); return r; }
    }
    /* an account or password change that was reported done must survive a power cut */
    int s = vfs_sync();
    return s ? s : r;
}

/* Cut the next line off *cursor (in place). NULL at the end. */
static char *next_line(char **cursor)
{
    char *line = *cursor;
    if (!*line) return NULL;
    char *nl = strchr(line, '\n');
    if (nl) { *nl = 0; *cursor = nl + 1; } else { *cursor = line + strlen(line); }
    return line;
}

static int split_fields(char *line, char **f, int max)
{
    int n = 0;
    while (n < max) {
        f[n++] = line;
        char *colon = strchr(line, ':');
        if (!colon) break;
        *colon = 0;
        line = colon + 1;
    }
    return n;
}

static int find_user(const char *name, int uid, struct user *u)
{
    uint16_t saved = become_root();
    char *db = read_db("/etc/passwd"), *cur = db, *line, *f[7];
    restore_uid(saved);
    int r = VE_NOENT;
    if (!db) return VE_IO;
    while ((line = next_line(&cur))) {
        uint32_t id, gid;
        if (line[0] == '#' || split_fields(line, f, 7) < 6) continue;
        if (!parse_u32(f[2], &id) || !parse_u32(f[3], &gid)) continue;
        if (name ? strcmp(f[0], name) != 0 : (int)id != uid) continue;
        strlcpy(u->name, f[0], sizeof(u->name));
        u->uid = (uint16_t)id;
        u->gid = (uint16_t)gid;
        strlcpy(u->home, f[5], sizeof(u->home));
        r = 0;
        break;
    }
    kfree(db);
    return r;
}

/* The index-th account in /etc/passwd (0-based), for lists of users. 0, or VE_NOENT past the end. */
int user_at(int index, struct user *u)
{
    uint16_t saved = become_root();
    char *db = read_db("/etc/passwd"), *cur = db, *line, *f[7];
    restore_uid(saved);
    int r = VE_NOENT;
    if (!db) return VE_IO;
    while ((line = next_line(&cur))) {
        uint32_t id, gid;
        if (line[0] == '#' || split_fields(line, f, 7) < 6) continue;
        if (!parse_u32(f[2], &id) || !parse_u32(f[3], &gid) || index-- > 0) continue;
        strlcpy(u->name, f[0], sizeof(u->name));
        u->uid = (uint16_t)id;
        u->gid = (uint16_t)gid;
        strlcpy(u->home, f[5], sizeof(u->home));
        r = 0;
        break;
    }
    kfree(db);
    return r;
}

int user_by_name(const char *name, struct user *u) { return find_user(name, 0, u); }

/* Looking a user up reads and parses the database, and every program start needs the home of its user: the
 * last answers are kept while the database is unchanged (vfs_passwd_generation). */
#define KNOWN_USERS 4
static struct { bool used; uint32_t generation; struct user u; } known[KNOWN_USERS];
static unsigned known_next;

int user_by_uid(uint16_t uid, struct user *u)
{
    uint32_t generation = vfs_passwd_generation();      /* before the read: a change during it makes the copy old */
    irq_state_t f = arch_irq_save();
    for (int i = 0; i < KNOWN_USERS; i++) {
        if (!known[i].used || known[i].u.uid != uid || known[i].generation != generation) continue;
        *u = known[i].u;
        arch_irq_restore(f);
        return 0;
    }
    arch_irq_restore(f);
    int r = find_user(NULL, uid, u);
    if (r) return r;                                    /* an unknown user is asked for again */
    f = arch_irq_save();
    unsigned slot = known_next++ % KNOWN_USERS;
    known[slot].used = true;
    known[slot].generation = generation;
    known[slot].u = *u;
    arch_irq_restore(f);
    return 0;
}

/* Copy 'path' without the line whose first field is 'name'; optionally append a new line */
static int replace_line(const char *path, const char *name, const char *new_line, uint16_t mode)
{
    char *db = read_db(path), *out = kmalloc(DB_MAX), *cur = db, *line;
    int r = VE_IO, len = 0;
    size_t nlen = strlen(name);
    if (db && out && strlen(db) >= DB_MAX - 1) r = VE_NOSPC;       /* read_db cut it: rewriting would drop accounts */
    else if (db && out) {
        out[0] = 0;
        while ((line = next_line(&cur))) {
            if (!strncmp(line, name, nlen) && line[nlen] == ':') continue;
            len += ksnprintf(out + len, DB_MAX - len, "%s\n", line);
            if (len >= DB_MAX) break;
        }
        if (new_line && len < DB_MAX) len += ksnprintf(out + len, DB_MAX - len, "%s\n", new_line);
        r = len < DB_MAX ? write_db(path, out, VO_TRUNC, mode) : VE_NOSPC;
    }
    kfree(db);
    kfree(out);
    return r;
}

bool user_name_valid(const char *s)
{
    if (!strcmp(s, "root") || !strcmp(s, ADMIN_GROUP)) return false;       /* taken by the system */
    if (!((*s >= 'a' && *s <= 'z') || *s == '_')) return false;
    size_t n = strlen(s);
    if (n >= USER_NAME_MAX) return false;
    for (; *s; s++)
        if (!((*s >= 'a' && *s <= 'z') || (*s >= '0' && *s <= '9') || *s == '_' || *s == '-')) return false;
    return true;
}

/* The uid for the next new account. A uid is never given out twice, so a new account cannot meet what a
 * deleted one left behind under its uid (files, per-user app data). The answer is the larger of the number
 * in NEXT_UID_PATH and (highest uid in /etc/passwd + 1); a missing or unreadable counter file therefore
 * falls back to the accounts that exist. May be above LAST_UID: then there is none left. 0 when a file could
 * not be read. Call as root. */
static uint32_t next_uid(void)
{
    uint32_t next = FIRST_UID, v;
    char *db = read_db("/etc/passwd"), *cur = db, *line, *f[7];
    if (!db) return 0;
    while ((line = next_line(&cur)))
        if (line[0] != '#' && split_fields(line, f, 7) >= 6 && parse_u32(f[2], &v) && v >= next && v <= 0xFFFF) next = v + 1;
    kfree(db);
    if (!(db = read_db(NEXT_UID_PATH))) return 0;
    {
        char *nl = strchr(db, '\n');
        if (nl && !nl[1]) {                         /* exactly one line, or the file is not ours */
            *nl = 0;
            if (parse_u32(db, &v) && v > next && v <= LAST_UID + 1u) next = v;
        }
        kfree(db);
    }
    return next;
}

static int store_next_uid(uint32_t next)
{
    char line[16];
    ksnprintf(line, sizeof(line), "%u\n", (unsigned)next);
    int r = write_db(NEXT_UID_PATH, line, VO_TRUNC, 0644);
    return r < 0 ? r : 0;
}

/* ---- who may change accounts (include/users.h) ---- */
int (*user_consent_hook)(const char *action, const char *target);

/* The kernel's own root: the serial console, ssh, services. A process is never this, whatever it runs as. */
static bool trusted_root(void) { return current_task->uid == 0 && !current_task->proc; }

/* The one test for "may do this to another account": the kernel's root, or an administrator's consent to
 * exactly this action on this name, which is used up by asking. */
static bool may_manage(const char *action, const char *target)
{
    return trusted_root() || (user_consent_hook && user_consent_hook(action, target));
}

static bool in_list(const char *list, const char *name)
{
    size_t n = strlen(name);
    for (const char *p = list; *p; ) {
        const char *e = strchr(p, ',');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len == n && !strncmp(p, name, n)) return true;
        p += len + (e ? 1 : 0);
    }
    return false;
}

/* The member list of the admin group into out. false when /etc/group has no such line or cannot be read. */
static bool admin_members(char *out, size_t max)
{
    uint16_t saved = become_root();
    char *db = read_db("/etc/group"), *cur = db, *line, *f[4];
    restore_uid(saved);
    bool found = false;
    out[0] = 0;
    while (db && !found && (line = next_line(&cur)))
        if (split_fields(line, f, 4) == 4 && !strcmp(f[0], ADMIN_GROUP) && !strcmp(f[2], "10")) { strlcpy(out, f[3], max); found = true; }
    kfree(db);
    return found;
}

bool user_is_admin(uint16_t uid)
{
    struct user u;
    char list[GROUP_LINE];
    if (uid == 0) return true;
    return !user_by_uid(uid, &u) && admin_members(list, sizeof(list)) && in_list(list, u.name);
}

/* Is `name` the only ordinary administrator while there are other ordinary accounts? Taking it away then
 * would leave a system on whose screen nobody can approve anything. */
static bool last_admin(const char *name)
{
    struct user u;
    char list[GROUP_LINE];
    bool is = false, other_admin = false, others = false;
    if (!admin_members(list, sizeof(list))) return false;
    int r;
    for (int i = 0; !(r = user_at(i, &u)); i++) {
        if (u.uid < FIRST_UID) continue;
        bool admin = in_list(list, u.name);
        if (!strcmp(u.name, name)) is = admin;
        else { others = true; other_admin |= admin; }
    }
    if (r != VE_NOENT) return true;             /* the list could not be read to its end: keep the account */
    return is && others && !other_admin;
}

/* Rewrite the admin line with `name` in it or not. Call with db_lock held; no permission check. */
static int admin_update(const char *name, bool on)
{
    char list[GROUP_LINE], line[GROUP_LINE];
    if (!admin_members(list, sizeof(list))) strlcpy(list, "root", sizeof(list));
    if (on == in_list(list, name)) return 0;
    int len = ksnprintf(line, sizeof(line), "%s:", ADMIN_KEY), head = len;
    for (char *p = list, *e; *p; p = e) {           /* copy every member but `name` */
        e = strchr(p, ',');
        if (e) *e++ = 0; else e = p + strlen(p);
        if (*p && strcmp(p, name) && len < (int)sizeof(line))
            len += ksnprintf(line + len, sizeof(line) - len, "%s%s", len > head ? "," : "", p);
    }
    if (on && len < (int)sizeof(line)) len += ksnprintf(line + len, sizeof(line) - len, "%s%s", len > head ? "," : "", name);
    if (len >= (int)sizeof(line) - 1) return VE_NOSPC;
    uint16_t saved = become_root();
    int r = replace_line("/etc/group", ADMIN_KEY, line, 0644);
    restore_uid(saved);
    return r < 0 ? r : 0;
}

int user_set_admin(const char *name, bool on)
{
    struct user u;
    int r = user_by_name(name, &u);
    if (r) return r;
    if (u.uid == 0) return on ? 0 : VE_ACCES;       /* root is always an administrator */
    if (!may_manage(on ? "user-promote" : "user-demote", name)) return VE_ACCES;
    rmutex_lock(&db_lock);
    r = user_by_name(name, &u);
    if (!r && on && user_password_state(name) != PW_OK) r = UE_NO_PASSWORD;
    if (!r && !on && last_admin(name)) r = UE_LAST_ADMIN;
    if (!r) r = admin_update(name, on);
    rmutex_unlock(&db_lock);
    return r;
}

/* ---- what else is kept of an account ---- */

/* Printable, without ':' (the field separator), at most USER_FULL_NAME_MAX bytes */
static bool full_name_ok(const char *s)
{
    size_t n = 0;
    for (; s[n]; n++)
        if (n >= USER_FULL_NAME_MAX || (unsigned char)s[n] < 0x20 || s[n] == 0x7F || s[n] == ':') return false;
    return true;
}

int user_set_full_name(const char *name, const char *full)
{
    struct user u;
    char line[USER_NAME_MAX + USER_FULL_NAME_MAX + 2 * 48 + 40], *f[7], *copy, *cur, *l;
    int r = user_by_name(name, &u);
    if (r) return r;
    if (!full_name_ok(full)) return VE_INVAL;
    if (u.uid != current_task->uid && !may_manage("user-name", name)) return VE_ACCES;
    rmutex_lock(&db_lock);
    uint16_t saved = become_root();
    copy = read_db("/etc/passwd");
    cur = copy;
    r = copy ? VE_NOENT : VE_IO;
    while (copy && (l = next_line(&cur))) {
        if (split_fields(l, f, 7) != 7 || strcmp(f[0], name)) continue;
        int len = ksnprintf(line, sizeof(line), "%s:%s:%s:%s:%s:%s:%s", f[0], f[1], f[2], f[3], full, f[5], f[6]);
        r = len < (int)sizeof(line) - 1 ? replace_line("/etc/passwd", name, line, 0644) : VE_NOSPC;
        break;
    }
    kfree(copy);
    restore_uid(saved);
    rmutex_unlock(&db_lock);
    return r < 0 ? r : 0;
}

/* The account that may be signed in without a password at boot: an ordinary one that exists and can sign in */
static bool may_autologin(const char *name, struct user *u)
{
    if (user_by_name(name, u) || u->uid < FIRST_UID) return false;
    int st = user_password_state(name);
    return st == PW_OK || st == PW_EMPTY;
}

int user_autologin(struct user *u)
{
    uint16_t saved = become_root();
    char *db = read_db(AUTOLOGIN_PATH), *cur = db, *line;
    restore_uid(saved);
    line = db ? next_line(&cur) : NULL;
    int r = line && may_autologin(line, u) ? 0 : VE_NOENT;
    kfree(db);
    return r;
}

/* Call with db_lock held */
static int store_autologin(const char *name)
{
    char text[USER_NAME_MAX + 2];
    ksnprintf(text, sizeof(text), "%s\n", name);
    uint16_t saved = become_root();
    int r = write_db(AUTOLOGIN_PATH, text, VO_TRUNC, 0644);
    restore_uid(saved);
    return r < 0 ? r : 0;
}

int user_set_autologin(const char *name, bool on)
{
    struct user u, now;
    int r = user_by_name(name, &u);
    if (r) return r;
    if (on && !may_autologin(name, &u)) return VE_INVAL;           /* never root, never a locked account */
    if (!may_manage("user-autologin", name)) return VE_ACCES;      /* one's own too: it opens the machine */
    rmutex_lock(&db_lock);
    if (on) r = store_autologin(name);
    else if (!user_autologin(&now) && !strcmp(now.name, name)) r = store_autologin("");
    rmutex_unlock(&db_lock);
    return r;
}

void user_record_login(const char *name, uint32_t when)
{
    char line[USER_NAME_MAX + 16];
    ksnprintf(line, sizeof(line), "%s:%u", name, (unsigned)when);
    rmutex_lock(&db_lock);
    uint16_t saved = become_root();
    struct vstat st;
    if (vfs_stat(LASTLOG_PATH, &st) == VE_NOENT) write_db(LASTLOG_PATH, "", VO_TRUNC, 0644);
    replace_line(LASTLOG_PATH, name, line, 0644);
    restore_uid(saved);
    rmutex_unlock(&db_lock);
}

int user_picture(const char *name)
{
    uint16_t saved = become_root();
    char *db = read_db(AVATARS_PATH), *cur = db, *line, *f[2];
    restore_uid(saved);
    uint32_t id = 0;
    while (db && (line = next_line(&cur)))
        if (split_fields(line, f, 2) == 2 && !strcmp(f[0], name)) {
            if (!parse_u32(f[1], &id) || id > AVATAR_OWN) id = 0;
            break;
        }
    kfree(db);
    return (int)id;
}

/* May the caller change this account's picture? Asks once: a consent is good for one use. */
static int picture_allowed(const char *name)
{
    struct user u;
    int r = user_by_name(name, &u);
    if (r) return r;
    return u.uid == current_task->uid || may_manage("user-picture", name) ? 0 : VE_ACCES;
}

/* Under db_lock, as root */
static int store_picture_number(const char *name, int id)
{
    char line[USER_NAME_MAX + 8];
    struct vstat st;
    ksnprintf(line, sizeof(line), "%s:%d", name, id);
    if (vfs_stat(AVATARS_PATH, &st) == VE_NOENT) write_db(AVATARS_PATH, "", VO_TRUNC, 0644);
    int r = replace_line(AVATARS_PATH, name, id ? line : NULL, 0644);
    return r < 0 ? r : 0;
}

int user_picture_image(const char *name, uint32_t *pixels)
{
    PATH_BUF(path);
    if (!path) return VE_NOMEM;
    struct user u;
    int r = user_by_name(name, &u);             /* also: the name is safe to put into a path */
    if (r) return r;
    ksnprintf(path, VPATH_MAX, AVATAR_IMAGE, name);
    uint16_t saved = become_root();
    struct vstat st;
    int fd = vfs_open(path, VO_READ);
    r = fd < 0 ? fd : vfs_fstat(fd, &st);
    if (!r && (st.type != VT_FILE || st.size != AVATAR_OWN_BYTES)) r = VE_INVAL;
    for (int done = 0, n; !r && done < AVATAR_OWN_BYTES; done += n)
        if ((n = vfs_read(fd, (uint8_t *)pixels + done, AVATAR_OWN_BYTES - done)) <= 0) r = VE_IO;
    if (fd >= 0) vfs_close(fd);
    restore_uid(saved);
    for (int i = 0; !r && i < AVATAR_LARGE * AVATAR_LARGE; i++) pixels[i] |= 0xFF000000u;
    return r;
}

int user_set_picture(const char *name, int id)
{
    if (id < 0 || id > AVATAR_OWN) return VE_INVAL;
    int r = picture_allowed(name);
    if (r) return r;
    PATH_BUF(path);
    if (!path) return VE_NOMEM;
    struct vstat st;
    rmutex_lock(&db_lock);
    uint16_t saved = become_root();
    ksnprintf(path, VPATH_MAX, AVATAR_IMAGE, name);
    if (id == AVATAR_OWN && (vfs_stat(path, &st) || st.size != AVATAR_OWN_BYTES)) r = VE_NOENT;
    if (!r) r = store_picture_number(name, id);
    restore_uid(saved);
    rmutex_unlock(&db_lock);
    return r;
}

int user_set_picture_image(const char *name, const uint32_t *pixels)
{
    int r = picture_allowed(name);
    if (r) return r;
    PATH_BUF(path);
    PATH_BUF(tmp);
    if (!path || !tmp) return VE_NOMEM;
    ksnprintf(path, VPATH_MAX, AVATAR_IMAGE, name);
    ksnprintf(tmp, VPATH_MAX, AVATAR_IMAGE ".new", name);
    rmutex_lock(&db_lock);
    uint16_t saved = become_root();
    int fd = vfs_open(tmp, VO_WRITE | VO_CREAT | VO_TRUNC);
    r = fd < 0 ? fd : 0;
    if (!r) {
        int n = vfs_write(fd, pixels, AVATAR_OWN_BYTES), c = vfs_close(fd);
        r = n != AVATAR_OWN_BYTES ? (n < 0 ? n : VE_NOSPC) : c < 0 ? c : 0;
        if (!r) r = vfs_rename(tmp, path);
        if (r) vfs_remove(tmp);
    }
    if (!r) r = store_picture_number(name, AVATAR_OWN);
    if (!r) r = vfs_sync();
    restore_uid(saved);
    rmutex_unlock(&db_lock);
    return r;
}

bool user_setup_needed(void)
{
    struct user u;
    int r;
    for (int i = 0; !(r = user_at(i, &u)); i++) {
        if (u.uid < FIRST_UID) continue;
        int st = user_password_state(u.name);
        if (st == PW_OK || st == PW_EMPTY || st == PW_NOUSER || user_is_admin(u.uid)) return false;
    }
    /* the whole list was read, and so was the password file */
    return r == VE_NOENT && user_password_state("root") != PW_NOUSER;
}

int user_home_ensure(const struct user *u)
{
    static const char *const sub[] = { "", "/Documents", "/Downloads", "/Desktop", "/Music", "/Pictures", "/Videos" };
    const int count = sizeof(sub) / sizeof(sub[0]);
    PATH_BUF(path);
    if (!path) return 15;
    struct vstat st;
    int bad = 0;
    if (u->home[0] != '/' || !u->home[1]) return USER_HOME_ROOT;       /* no home, or "/" */
    uint16_t saved = become_root();
    for (int i = 0; i < count; i++) {
        ksnprintf(path, VPATH_MAX, "%s%s", u->home, sub[i]);
        int r = vfs_stat(path, &st);
        if (!r) {                                   /* exists: never touched, whatever its owner and mode */
            if (st.type != VT_DIR) bad |= 1 << i;
        } else {
            r = vfs_mkdir_as(path, u->uid, u->gid, 0700);      /* theirs and closed in one step */
            if (r) bad |= 1 << i;
        }
        if (i == 0 && bad) { bad = (1 << count) - 1; break; }     /* without the home there is nowhere to put the rest */
    }
    restore_uid(saved);
    return bad;
}

/* Order: the uid counter first (a cut after it skips a uid, never repeats one), then the shadow and group
 * lines, and /etc/passwd last: the account exists only once everything it needs is there. What a cut
 * leaves behind (a locked shadow line, a group line) belongs to no account and is replaced by the next
 * user_add() of that name. */
static int add_account(const char *name, struct user *out);

/* Why no account can be called this, or 0 */
static int name_refused(const char *name)
{
    if (!strcmp(name, "root")) return VE_EXIST;
    return user_name_valid(name) ? 0 : VE_INVAL;
}

int user_add(const char *name, struct user *out)
{
    int r = name_refused(name);
    if (r) return r;
    return may_manage("user-add", name) ? add_account(name, out) : VE_ACCES;
}

/* The work of user_add(), without its questions */
static int add_account(const char *name, struct user *out)
{
    struct user u;
    char line[128];
    rmutex_lock(&db_lock);
    uint16_t saved = become_root();
    int r = user_by_name(name, &u);                     /* looked up under the lock: nobody adds it meanwhile */
    r = !r ? VE_EXIST : r == VE_NOENT ? 0 : r;
    uint32_t uid = r ? 0 : next_uid();
    if (!r) r = !uid ? VE_IO : uid > LAST_UID ? VE_NOSPC : store_next_uid(uid + 1);
    ksnprintf(line, sizeof(line), "%s:!", name);
    if (r >= 0) r = replace_line("/etc/shadow", name, line, 0600);
    ksnprintf(line, sizeof(line), "%s:x:%u:", name, (unsigned)uid);
    if (r >= 0) r = replace_line("/etc/group", name, line, 0644);
    ksnprintf(line, sizeof(line), "%s:x:%u:%u::/home/%s:/bin/sh", name, (unsigned)uid, (unsigned)uid, name);
    if (r >= 0) r = replace_line("/etc/passwd", name, line, 0644);
    restore_uid(saved);
    rmutex_unlock(&db_lock);
    if (r < 0) return r;
    r = user_by_name(name, out);
    if (!r && (user_home_ensure(out) & USER_HOME_ROOT)) r = VE_IO;      /* a leftover /home/<name> is kept as it is */
    return r;
}

static int set_password(const char *name, const char *password, const char *expected);
static int chosen_password_ok(const char *password);
extern void (*user_password_hook)(const char *name, const char *old_password, const char *new_password);
void (*user_removed_hook)(const struct user *u, bool delete_secrets);

int user_create(const char *name, const char *password, bool admin)
{
    struct user u;
    int r = name_refused(name);
    if (!r && !trusted_root()) r = chosen_password_ok(password);
    if (r) return r;
    if (!may_manage(admin ? "user-add-admin" : "user-add", name)) return VE_ACCES;    /* one consent for all of it */
    r = add_account(name, &u);
    if (r) return r;
    r = set_password(name, password, NULL);
    if (!r && admin) {
        rmutex_lock(&db_lock);
        r = admin_update(name, true);
        rmutex_unlock(&db_lock);
    }
    if (!r && user_password_hook) user_password_hook(name, NULL, password);
    return r;
}


/* Order: the uid counter (so the uid stays taken), then /etc/passwd: from there on the account is gone, and
 * the shadow and group lines that a cut would leave behind belong to nobody. */
/* Why `name` cannot be removed by anybody, or 0 */
static int delete_refused(const char *name, struct user *u)
{
    int r = user_by_name(name, u);
    if (r) return r;
    if (u->uid == 0 || u->uid == current_task->uid) return VE_ACCES;   /* never root, never oneself */
    if (session_uid() == (int)u->uid) return UE_SIGNED_IN;          /* no session may run for a deleted uid */
    return last_admin(name) ? UE_LAST_ADMIN : 0;
}

int user_delete(const char *name, bool delete_secrets)
{
    struct user u;
    int r = delete_refused(name, &u);
    if (r) return r;                        /* before the consent: a refusal does not use it up */
    if (!may_manage(delete_secrets ? "user-delete-data" : "user-delete", name)) return VE_ACCES;
    rmutex_lock(&db_lock);
    r = delete_refused(name, &u);
    if (!r) {
        uint16_t saved = become_root();
        uint32_t next = next_uid();         /* while the account still counts: its uid stays taken for good */
        r = next ? store_next_uid(next) : VE_IO;
        if (!r) r = admin_update(name, false);
        struct user chosen;
        if (!r && !user_autologin(&chosen) && !strcmp(chosen.name, name)) r = store_autologin("");
        struct vstat st;
        if (!r && !vfs_stat(LASTLOG_PATH, &st)) r = replace_line(LASTLOG_PATH, name, NULL, 0644);
        if (!r && !vfs_stat(AVATARS_PATH, &st)) r = replace_line(AVATARS_PATH, name, NULL, 0644);
        PATH_BUF(picture);
        if (!r && !picture) r = VE_NOMEM;
        if (!r) ksnprintf(picture, VPATH_MAX, AVATAR_IMAGE, name);
        if (!r && !vfs_stat(picture, &st)) r = vfs_remove(picture);
        if (!r) r = replace_line("/etc/passwd", name, NULL, 0644);
        if (!r) r = replace_line("/etc/shadow", name, NULL, 0600);
        char own[USER_NAME_MAX + 12];            /* the user's own group, never that of the administrators */
        ksnprintf(own, sizeof(own), "%s:x:%u", name, (unsigned)u.gid);
        if (!r) r = replace_line("/etc/group", own, NULL, 0644);
        restore_uid(saved);
    }
    rmutex_unlock(&db_lock);
    if (!r && user_removed_hook) user_removed_hook(&u, delete_secrets);     /* first: a running vault locks itself */
    if (!r && delete_secrets) user_secrets_remove(u.uid);
    return r;
}

int user_del(const char *name) { return user_delete(name, false); }

/* Fetch the password field of 'name' from /etc/shadow */
static int get_shadow(const char *name, char *out, size_t max)
{
    uint16_t saved = become_root();
    char *db = read_db("/etc/shadow"), *cur = db, *line, *f[2];
    restore_uid(saved);
    int r = PW_NOUSER;
    if (!db) return PW_NOUSER;
    while ((line = next_line(&cur))) {
        if (split_fields(line, f, 2) < 2 || strcmp(f[0], name)) continue;
        strlcpy(out, f[1], max);
        r = 0;
        break;
    }
    kfree(db);
    return r;
}

int user_password_state(const char *name)
{
    char field[128];
    if (get_shadow(name, field, sizeof(field))) return PW_NOUSER;
    if (!field[0]) return PW_EMPTY;
    return field[0] == '$' ? PW_OK : PW_LOCKED;
}

static void to_hex(const uint8_t *in, int n, char *out)
{
    for (int i = 0; i < n; i++) ksnprintf(out + 2 * i, 3, "%02x", in[i]);
}

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static int set_password(const char *name, const char *password, const char *expected);

/* Longer than USER_PASSWORD_MAX? Looks at no more than that many bytes + 1. */
static bool too_long(const char *password)
{
    for (int i = 0; i <= USER_PASSWORD_MAX; i++) if (!password[i]) return false;
    return true;
}

/* Spend the time of a real password check (same iteration count) when there is nothing to check: an unknown
 * user, a locked account. Without it the answer comes sooner and tells an attacker which names exist. */
void user_check_dummy(const char *password)
{
    static const uint8_t salt[16] = { 'c', '3', 'o', 's', 'd', 'u', 'm', 'm', 'y', 0, 0, 0, 0, 0, 0, 0 };
    uint8_t hash[32];
    pbkdf2_sha256(too_long(password) ? "" : password, salt, sizeof(salt), PW_ITER, hash);
    crypto_wipe(hash, sizeof(hash));
}

/* Compare the password with one /etc/shadow field, "$p5$<iter>$<salt>$<hash>" (the field is cut up).
 * PW_OK, PW_WRONG, or PW_LOCKED for a field that is not a hash of ours. *weak: an older, cheaper hash. */
static int check_field(char *field, const char *password, bool *weak)
{
    char hex[65], *iter_s = field + 4, *salt_s, *hash_s;
    uint8_t salt[16], hash[32];
    uint32_t iter;
    if (strncmp(field, "$p5$", 4) || !(salt_s = strchr(iter_s, '$'))) return PW_LOCKED;
    *salt_s++ = 0;
    if (!(hash_s = strchr(salt_s, '$'))) return PW_LOCKED;
    *hash_s++ = 0;
    size_t saltlen = strlen(salt_s) / 2;
    if (!parse_u32(iter_s, &iter) || iter > 100000 || saltlen > sizeof(salt) || strlen(hash_s) != 64) return PW_LOCKED;
    for (size_t i = 0; i < saltlen; i++) {
        int hi = hex_nibble(salt_s[2 * i]), lo = hex_nibble(salt_s[2 * i + 1]);
        if (hi < 0 || lo < 0) return PW_LOCKED;
        salt[i] = (uint8_t)(hi << 4 | lo);
    }
    pbkdf2_sha256(password, salt, saltlen, iter, hash);
    to_hex(hash, 32, hex);
    uint8_t diff = 0;
    for (int i = 0; i < 64; i++) diff |= (uint8_t)(hex[i] ^ hash_s[i]);     /* constant time */
    crypto_wipe(hash, sizeof(hash));
    crypto_wipe(hex, sizeof(hex));
    *weak = iter < PW_ITER;
    return diff ? PW_WRONG : PW_OK;
}

int user_check_password(const char *name, const char *password)
{
    char field[128], old[128];
    bool weak = false;
    if (get_shadow(name, field, sizeof(field))) return PW_NOUSER;     /* one read: state and hash belong together */
    int r = !field[0] ? PW_EMPTY : field[0] != '$' ? PW_LOCKED :
            too_long(password) ? PW_WRONG : PW_OK;  /* too long cannot have been set; unbounded input is not hashed */
    if (r == PW_OK) {
        strlcpy(old, field, sizeof(old));
        r = check_field(field, password, &weak);
        /* old, cheaper hash: store a stronger one now, unless the password was changed meanwhile */
        if (r == PW_OK && weak) set_password(name, password, old);
        crypto_wipe(old, sizeof(old));
    }
    crypto_wipe(field, sizeof(field));
    return r;
}

/* ---- user_verify_password(): the check with the wait inside (include/users.h) ---- */
#define VERIFY_FORGET_MS (15u * 60 * 1000)      /* wrong attempts older than this no longer count */
struct attempts {
    char name[USER_NAME_MAX];
    int fails;                                  /* wrong attempts in a row; 0 = the place is free */
    uint32_t fail_at, retry_at;                 /* ticks of the last one, and when the next attempt may come */
};
/* Per source: USER_VERIFY_SLOTS names, then the place shared by the names that found none */
static struct attempts attempts[USER_VERIFY_SOURCES][USER_VERIFY_SLOTS + 1];
static bool verify_running[USER_VERIFY_SOURCES];        /* one check per source at a time */
static struct rmutex verify_lock = RMUTEX_INIT;

/* The place where this name is counted, or NULL when it has none and take is false. With take a free place
 * is used, else one whose attempts are forgotten, else the shared one: a count that still matters is never
 * given up, whatever names somebody throws at the table. Call with verify_lock held. */
static struct attempts *attempts_of(int source, const char *name, bool take)
{
    struct attempts *tab = attempts[source], *shared = &tab[USER_VERIFY_SLOTS], *free = NULL;
    bool fits = strlen(name) < USER_NAME_MAX;
    for (int i = 0; i <= USER_VERIFY_SLOTS; i++)        /* what is old enough is forgotten */
        if (tab[i].fails && ticks - tab[i].fail_at > VERIFY_FORGET_MS) memset(&tab[i], 0, sizeof(tab[i]));
    for (int i = 0; fits && i < USER_VERIFY_SLOTS; i++) {
        if (tab[i].fails && !strcmp(tab[i].name, name)) return &tab[i];
        if (!tab[i].fails && !free) free = &tab[i];
    }
    if (fits && free) {
        if (take) strlcpy(free->name, name, sizeof(free->name));
        return take ? free : NULL;
    }
    return take || shared->fails ? shared : NULL;       /* no place of its own: the shared count is its count */
}

static int attempts_wait(const struct attempts *a)
{
    int32_t ms = a && a->fails ? (int32_t)(a->retry_at - ticks) : 0;
    return ms > 0 ? (ms + 999) / 1000 : 0;
}

int user_verify_wait(const char *name, int source)
{
    if (!name || source < 0 || source >= USER_VERIFY_SOURCES) return 0;
    rmutex_lock(&verify_lock);
    int w = attempts_wait(attempts_of(source, name, false));
    rmutex_unlock(&verify_lock);
    return w;
}

int user_verify_password(const char *name, const char *password, int source, int *wait_s)
{
    if (wait_s) *wait_s = 0;
    if (!name || !password || source < 0 || source >= USER_VERIFY_SOURCES) return USER_VERIFY_WRONG;
    rmutex_lock(&verify_lock);
    int w = attempts_wait(attempts_of(source, name, false));
    if (!w && verify_running[source]) w = 1;    /* checks of one source do not run side by side */
    if (!w) verify_running[source] = true;
    rmutex_unlock(&verify_lock);
    if (w) { if (wait_s) *wait_s = w; return USER_VERIFY_WAIT; }

    /* No password set, locked, unknown: never a match, and it costs as much as a wrong password */
    struct user before, after;
    int had = user_by_name(name, &before);
    int st = user_password_state(name);
    bool ok = st == PW_OK && user_check_password(name, password) == PW_OK;
    if (st != PW_OK) user_check_dummy(password);
    /* the hash was made without a lock: the account may have gone meanwhile, or be another of that name */
    int has = user_by_name(name, &after);
    bool replaced = had != has || (!had && before.uid != after.uid);

    rmutex_lock(&verify_lock);
    verify_running[source] = false;
    if (replaced) {                             /* what was checked is not this account: nothing to record */
        rmutex_unlock(&verify_lock);
        return USER_VERIFY_WRONG;
    }
    struct attempts *a = attempts_of(source, name, !ok);
    if (ok) {
        /* only this name's own count starts again; the shared place holds other names' attempts too */
        if (a && a != &attempts[source][USER_VERIFY_SLOTS]) memset(a, 0, sizeof(*a));
    } else {
        if (a->fails < 100) a->fails++;
        a->fail_at = ticks;
        uint32_t s = a->fails < 3 ? 1 : (a->fails > 6 ? 60 : 5u << (a->fails - 3));
        a->retry_at = a->fail_at + (s > 60 ? 60 : s) * 1000;
        if (wait_s) *wait_s = attempts_wait(a);
    }
    rmutex_unlock(&verify_lock);
    return ok ? USER_VERIFY_OK : USER_VERIFY_WRONG;
}

/* expected: NULL, or the shadow field that must still be there for the new one to be written */
static int set_password(const char *name, const char *password, const char *expected)
{
    struct user u;
    char line[160], salt_hex[33], hash_hex[65];
    uint8_t salt[16], hash[32];
    int r = user_by_name(name, &u);
    if (r) return r;
    if (too_long(password)) return VE_INVAL;
    if (password[0]) {
        if (random_get(salt, sizeof(salt)) != 0) return VE_IO;     /* no entropy yet: no predictable salt */
        pbkdf2_sha256(password, salt, sizeof(salt), PW_ITER, hash);
        to_hex(salt, sizeof(salt), salt_hex);
        to_hex(hash, 32, hash_hex);
        ksnprintf(line, sizeof(line), "%s:$p5$%d$%s$%s", name, PW_ITER, salt_hex, hash_hex);
    } else {
        ksnprintf(line, sizeof(line), "%s:", name);
    }
    /* the hash was made without the lock; the account may have gone meanwhile, or be another of that name */
    rmutex_lock(&db_lock);
    struct user now;
    r = user_by_name(name, &now);
    if (!r && now.uid != u.uid) r = VE_NOENT;
    if (!r && expected) {
        char field[128];
        if (get_shadow(name, field, sizeof(field)) || strcmp(field, expected)) r = VE_NOENT;
        crypto_wipe(field, sizeof(field));
    }
    if (!r) {
        uint16_t saved = become_root();
        r = replace_line("/etc/shadow", name, line, 0600);
        restore_uid(saved);
    }
    rmutex_unlock(&db_lock);
    crypto_wipe(hash, sizeof(hash));
    crypto_wipe(hash_hex, sizeof(hash_hex));
    crypto_wipe(line, sizeof(line));
    return r;
}

int user_set_password(const char *name, const char *password)
{
    struct user u;
    int r = user_by_name(name, &u);
    if (r) return r;
    if (!password[0] && u.uid && user_is_admin(u.uid)) return UE_NO_PASSWORD;
    if (!trusted_root() && (u.uid == 0 || !may_manage("user-password", name))) return VE_ACCES;
    return set_password(name, password, NULL);
}

void (*user_password_hook)(const char *name, const char *old_password, const char *new_password);

static int change_password(const char *name, const char *old_password, const char *new_password)
{
    int r = set_password(name, new_password, NULL);
    if (!r && user_password_hook) user_password_hook(name, old_password, new_password);
    return r;
}

/* A user may choose this one: 0, or VE_INVAL */
static int chosen_password_ok(const char *password)
{
    size_t n = strlen(password);
    return n < USER_PASSWORD_MIN || too_long(password) ? VE_INVAL : 0;
}

int user_change_own_password(const char *name, const char *old_password, const char *new_password, int *wait_s)
{
    struct user u;
    if (wait_s) *wait_s = 0;
    int r = user_by_name(name, &u);
    if (r) return r;
    if (u.uid != current_task->uid) return VE_ACCES;
    if ((r = chosen_password_ok(new_password))) return r;
    int st = user_password_state(name);
    if (st == PW_OK) {
        int v = user_verify_password(name, old_password, USER_VERIFY_OTHER, wait_s);
        if (v != USER_VERIFY_OK) return v == USER_VERIFY_WAIT ? UE_WAIT : UE_AUTH;
    } else if (st != PW_EMPTY) {
        return VE_ACCES;                    /* a locked account */
    } else if (old_password[0]) {
        return UE_AUTH;
    }
    return change_password(name, st == PW_OK ? old_password : NULL, new_password);
}

int user_change_password(const char *name, const char *old_password, const char *new_password)
{
    struct user u;
    int r = user_by_name(name, &u);
    if (r) return r;
    if (!new_password[0] && u.uid && user_is_admin(u.uid)) return UE_NO_PASSWORD;
    if (trusted_root()) return change_password(name, old_password, new_password);
    if (u.uid == current_task->uid && old_password) return user_change_own_password(name, old_password, new_password, NULL);
    if ((r = chosen_password_ok(new_password))) return r;
    if (u.uid == 0 || !may_manage("user-password", name)) return VE_ACCES;    /* root's: by root alone */
    return change_password(name, old_password, new_password);
}

/* Create the account files and default configuration on a fresh filesystem */
void users_init(void)
{
    struct vstat st;
    static const struct { const char *path, *text; uint16_t mode; } defaults[] = {
        { "/etc/passwd", "root:x:0:0:root:/root:/bin/sh\n", 0644 },
        { "/etc/shadow", "root:\n", 0600 },
        { "/etc/group", "root:x:0:\n", 0644 },
        { "/etc/hostname", "meoos\n", 0644 },
        { "/etc/inittab",
          "# Run at boot, as root. The system's own services are built in (see: service);\n"
          "# add services as files in /etc/services.d.\n"
          "# name:action:command\n"
          "#   sysinit  run once at boot and wait for it to finish\n"
          "#   once     start once at boot\n"
          "#   respawn  start at boot and restart whenever it exits\n"
          "rc:sysinit:sh /etc/rc\n", 0644 },
        { "/etc/rc", "# Commands in this file run once at boot, as root.\n", 0644 },
        { "/etc/timezone", TIME_ZONE_DEFAULT "\n", 0644 },
        { "/etc/ntp.conf", "# NTP server that timesync asks for the time: host or host:port\npool.ntp.org\n", 0644 },
        { "/etc/crontab",
          "# Jobs that run as root at their times. Times are local time (/etc/timezone).\n"
          "# minute hour day-of-month month day-of-week  command\n"
          "#   fields: * | n | a-b | a,b | */n      day-of-week: 0 = Sunday\n"
          "# 0 4 * * 1  reboot\n", 0644 },
    };
    for (unsigned i = 0; i < sizeof(defaults) / sizeof(defaults[0]); i++)
        if (vfs_stat(defaults[i].path, &st) == VE_NOENT)
            write_db(defaults[i].path, defaults[i].text, VO_TRUNC, defaults[i].mode);

    /* A group file from before there were administrators: add the group, with root in it */
    char members[GROUP_LINE];
    if (!admin_members(members, sizeof(members)))
        write_db("/etc/group", ADMIN_GROUP ":x:10:root\n", VO_APPEND, 0644);
}
