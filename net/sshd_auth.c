/* SSH server: login policy (see sshd_auth.h).
 *
 * Nothing in this file talks to the network. sshd.c parses a USERAUTH_REQUEST and asks here whether
 * a password or a public key is good for a user, and whether an address may try at all. */
#include "sshd_auth.h"
#include "ssh.h"
#include "vfs.h"
#include "pathbuf.h"
#include "sha256.h"
#include "monocypher.h"

#define CONFIG_DEFAULTS { true, ROOT_LOGIN_YES, 3, 30, 2, 22 }
struct sshd_config sshd_cfg = CONFIG_DEFAULTS;
static bool quiet;              /* the file is the one already reported on: do not log its problems again */

/* ---- /etc/ssh/sshd_config ---- */
#define CONFIG_MAX 2048

static const char default_config[] =
    "# MeoOS SSH server configuration. Changes apply to the next connection (Port: after a\n"
    "# reboot). Sessions that are open stay open.\n"
    "# One \"Keyword value\" per line; unknown lines are logged and ignored. See docs/network/ssh.md.\n"
    "\n"
    "#Port 22\n"
    "\n"
    "# Password logins. Set to \"no\" once your key works, above all on the internet.\n"
    "#PasswordAuthentication yes\n"
    "\n"
    "# yes | prohibit-password (root may log in with a key only) | no\n"
    "#PermitRootLogin yes\n"
    "\n"
    "# Failed attempts allowed on one connection before it is closed.\n"
    "#MaxAuthTries 3\n"
    "\n"
    "# Seconds a connection may take to log in before it is closed.\n"
    "#LoginGraceTime 30\n"
    "\n"
    "# Connections that may be open at once without having logged in yet.\n"
    "#MaxStartups 2\n";

static char lower(char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; }

/* Keywords are case-insensitive, as in OpenSSH */
static bool word_is(const char *a, const char *b)
{
    while (*a && lower(*a) == lower(*b)) { a++; b++; }
    return !*a && !*b;
}

static bool number(const char *v, uint32_t lo, uint32_t hi, uint16_t *out)
{
    uint32_t n;
    if (!parse_u32(v, &n) || n < lo || n > hi) return false;
    *out = (uint16_t)n;
    return true;
}

/* false = the value is not usable (the setting keeps its default) */
static bool apply(struct sshd_config *c, const char *key, const char *v)
{
    if (word_is(key, "PasswordAuthentication")) {
        if (word_is(v, "yes")) c->password_auth = true;
        else if (word_is(v, "no")) c->password_auth = false;
        else return false;
    } else if (word_is(key, "PermitRootLogin")) {
        if (word_is(v, "yes")) c->permit_root = ROOT_LOGIN_YES;
        else if (word_is(v, "prohibit-password") || word_is(v, "without-password")) c->permit_root = ROOT_LOGIN_KEY_ONLY;
        else if (word_is(v, "no")) c->permit_root = ROOT_LOGIN_NO;
        else return false;
    } else if (word_is(key, "MaxAuthTries")) {
        return number(v, 1, 20, &c->max_auth_tries);
    } else if (word_is(key, "LoginGraceTime")) {
        return number(v, 1, 600, &c->login_grace);       /* plain seconds; 0 (no limit) is not offered */
    } else if (word_is(key, "MaxStartups")) {
        return number(v, 1, 16, &c->max_startups);
    } else if (word_is(key, "Port")) {
        return number(v, 1, 65535, &c->port);
    } else {
        if (!quiet) kprintf("[sshd] %s: unknown option '%s' ignored\n", SSHD_CONFIG_PATH, key);
        return true;
    }
    return true;
}

/* Called at start and before every new session, so that edits apply to the next connection. The new
 * settings are built on the side and copied in one step: a session never sees a half-loaded mix. */
void sshd_config_load(void)
{
    static uint32_t last_sum;
    static bool loaded;
    struct vstat st;
    struct sshd_config c = CONFIG_DEFAULTS;
    uint32_t sum = 2166136261u;
    char *text = NULL;
    int n = 0;

    int r = vfs_stat(SSHD_CONFIG_PATH, &st);
    if (r == VE_NOENT) {
        vfs_mkdir("/etc/ssh");
        int fd = vfs_open(SSHD_CONFIG_PATH, VO_WRITE | VO_CREAT | VO_TRUNC);
        if (fd >= 0) {
            vfs_write(fd, default_config, sizeof(default_config) - 1);
            vfs_close(fd);
            vfs_chmod(SSHD_CONFIG_PATH, 0644);
        }
        goto install;
    }
    /* A file that somebody other than root can change must not decide who gets in */
    if (r || st.type != VT_FILE || st.uid != 0 || (st.mode & 022)) {
        sum = 1;
        quiet = loaded && sum == last_sum;
        if (!quiet) kprintf("[sshd] %s must be a file owned by root and writable only by root: using the defaults\n",
                            SSHD_CONFIG_PATH);
        goto install;
    }
    text = kmalloc(CONFIG_MAX);
    if (!text) return;                      /* keep the settings in force */
    int fd = vfs_open(SSHD_CONFIG_PATH, VO_READ);
    if (fd >= 0) {
        n = vfs_read(fd, text, CONFIG_MAX - 1);
        vfs_close(fd);
        if (n < 0) n = 0;
    }
    text[n] = 0;
    for (int i = 0; i < n; i++) sum = (sum ^ (uint8_t)text[i]) * 16777619u;
    quiet = loaded && sum == last_sum;
    if (st.size > CONFIG_MAX - 1 && !quiet)
        kprintf("[sshd] %s: only the first %d bytes are read\n", SSHD_CONFIG_PATH, CONFIG_MAX - 1);

    for (char *line = text, *next; *line; line = next) {
        next = line + strcspn(line, "\n");
        if (*next) *next++ = 0;
        line += strspn(line, " \t");
        if (!*line || *line == '#' || *line == '\r') continue;
        char *v = line + strcspn(line, " \t=");
        if (*v) *v++ = 0;
        v += strspn(v, " \t=");
        v[strcspn(v, " \t\r")] = 0;         /* first word of the value only */
        if ((!*v || !apply(&c, line, v)) && !quiet)
            kprintf("[sshd] %s: bad value '%s' for %s ignored\n", SSHD_CONFIG_PATH, v, line);
    }
    kfree(text);
install:
    {
        irq_state_t f = arch_irq_save();
        uint16_t port = loaded ? sshd_cfg.port : c.port;    /* the socket is bound once: a new Port needs a reboot */
        sshd_cfg = c;
        sshd_cfg.port = port;
        arch_irq_restore(f);
    }
    last_sum = sum;
    loaded = true;
}

/* ---- authorized_keys ---- */
#define KEY_LINE_MAX SSH_KEY_LINE_MAX

/* Does this line hold exactly 'key'? Lines with options, other key types or damaged base64 never match. */
static bool line_has_key(const char *line, const uint8_t key[32])
{
    uint8_t pk[32];
    return ssh_key_parse_line(line, pk) && crypto_verify32(pk, key) == 0;
}

/* Only the user (or root) may be able to change what decides who logs in as the user */
static bool safe_path(const char *path, int type, uint16_t uid, const char *who)
{
    struct vstat st;
    int r = vfs_stat(path, &st);
    if (r) return false;                    /* no file: simply no keys, nothing to report */
    if (st.type == type && (st.uid == uid || st.uid == 0) && !(st.mode & 022)) return true;
    if (st.type == VT_LINK) kprintf("[sshd] ignoring the keys of %s: %s is a symbolic link\n", who, path);
    else kprintf("[sshd] ignoring the keys of %s: %s has a bad owner or mode (%o)\n", who, path, (unsigned)st.mode);
    return false;
}

static bool key_in_file(const char *path, const uint8_t key[32])
{
    char line[KEY_LINE_MAX], chunk[64];
    int len = 0, n, fd = vfs_open(path, VO_READ);
    bool found = false, too_long = false;
    if (fd < 0) return false;
    /* Read to the end even after a match, so that the time does not tell the key's position */
    while ((n = vfs_read(fd, chunk, sizeof(chunk))) > 0) {
        for (int i = 0; i < n; i++) {
            if (chunk[i] != '\n') {
                if (len < KEY_LINE_MAX - 1) line[len++] = chunk[i]; else too_long = true;
                continue;
            }
            line[len] = 0;
            if (!too_long && line_has_key(line, key)) found = true;
            len = 0; too_long = false;
        }
    }
    vfs_close(fd);
    line[len] = 0;                          /* last line without a newline */
    if (!too_long && len && line_has_key(line, key)) found = true;
    return found;
}

static bool root_may(const struct user *u, bool with_password)
{
    if (u->uid != 0) return true;
    return sshd_cfg.permit_root == ROOT_LOGIN_YES || (sshd_cfg.permit_root == ROOT_LOGIN_KEY_ONLY && !with_password);
}

bool sshd_auth_pubkey(const char *name, const uint8_t key[32], struct user *out)
{
    PATH_BUF(dir);
    PATH_BUF(file);
    if (!dir || !file) return false;
    struct user u;
    if (user_by_name(name, &u) || !root_may(&u, false)) return false;
    if (ksnprintf(dir, VPATH_MAX, "%s/.ssh", u.home) >= (int)VPATH_MAX) return false;
    if (ksnprintf(file, VPATH_MAX, "%s/authorized_keys", dir) >= (int)VPATH_MAX) return false;
    /* the home directory counts too: whoever can write there can swap .ssh for another directory */
    if (!safe_path(u.home, VT_DIR, u.uid, u.name) || !safe_path(dir, VT_DIR, u.uid, u.name) ||
        !safe_path(file, VT_FILE, u.uid, u.name)) return false;
    if (!key_in_file(file, key)) return false;
    *out = u;
    return true;
}

/* ---- password ---- */
bool sshd_auth_password(const char *name, const char *password, struct user *out)
{
    struct user u;
    int state = user_check_password(name, password);
    if (state != PW_OK && state != PW_WRONG) {
        /* Unknown user, locked account or no password: spend the time of a real check anyway, so
         * that the answer does not arrive sooner than for a wrong password (user enumeration). */
        user_check_dummy(password);        /* same iteration count as a real hash (it was 1000 vs 5000) */
    }
    /* an account without a password cannot log in over the network */
    if (state != PW_OK || user_by_name(name, &u) || !root_may(&u, true)) return false;
    *out = u;
    return true;
}

/* ---- lockout ----
 * A small table of addresses that failed recently. From the LOCK_FREE-th failure on, the address is
 * refused for LOCK_BASE seconds, twice as long after every further failure, up to LOCK_CAP. An
 * entry is forgotten LOCK_FORGET seconds after its last failure or the end of its lock, or at a
 * successful login. The table lives in RAM: a reboot clears it.
 *
 * When all LOCK_SLOTS are taken, a new address replaces the entry that is not locked and failed
 * longest ago, or, if every entry is locked, the one whose lock ends first. An attacker with more
 * addresses than slots can therefore push entries out; see the limits in docs/network/ssh.md. */
#define LOCK_SLOTS  8
#define LOCK_FREE   5
#define LOCK_BASE   30
#define LOCK_CAP    3600
#define LOCK_FORGET 900

struct lock_entry {
    uint32_t addr;
    uint32_t last;          /* second of the last failure */
    uint32_t until;         /* locked until this second (0 = not locked) */
    uint8_t  fails;         /* 0 = free slot */
    bool     reported;      /* the refusal was logged once for this lock */
};
static struct lock_entry lock_table[LOCK_SLOTS];

/* Seconds since boot. 64-bit microseconds underneath, so it does not wrap in practice. */
static uint32_t now_s(void) { return (uint32_t)(platform_time_us() / 1000000u); }

static uint32_t entry_end(const struct lock_entry *e) { return e->until > e->last ? e->until : e->last; }

/* Callers hold interrupts off: sessions on different tasks share the table */
static struct lock_entry *lock_find(uint32_t addr, uint32_t now)
{
    struct lock_entry *hit = NULL;
    for (int i = 0; i < LOCK_SLOTS; i++) {
        struct lock_entry *e = &lock_table[i];
        if (e->fails && now > entry_end(e) + LOCK_FORGET) e->fails = 0;     /* expired */
        if (e->fails && e->addr == addr) hit = e;
    }
    return hit;
}

uint32_t sshd_lockout_remaining(uint32_t addr, bool *first)
{
    uint32_t now = now_s(), left = 0;
    irq_state_t f = arch_irq_save();
    struct lock_entry *e = lock_find(addr, now);
    if (first) *first = false;
    if (e && e->until > now) {
        left = e->until - now;
        if (first) *first = !e->reported;
        e->reported = true;
    }
    arch_irq_restore(f);
    return left;
}

uint32_t sshd_lockout_fail(uint32_t addr)
{
    uint32_t now = now_s(), locked = 0;
    irq_state_t f = arch_irq_save();
    struct lock_entry *e = lock_find(addr, now);
    if (!e) {
        struct lock_entry *victim = &lock_table[0];
        for (int i = 0; i < LOCK_SLOTS && victim->fails; i++) {
            struct lock_entry *c = &lock_table[i];
            bool c_locked = c->until > now, v_locked = victim->until > now;
            if (!c->fails) victim = c;
            else if (c_locked != v_locked) { if (!c_locked) victim = c; }
            else if (c_locked ? c->until < victim->until : c->last < victim->last) victim = c;
        }
        e = victim;
        memset(e, 0, sizeof(*e));
        e->addr = addr;
    }
    if (e->fails < 255) e->fails++;
    e->last = now;
    if (e->fails >= LOCK_FREE) {
        uint32_t steps = (uint32_t)(e->fails - LOCK_FREE);
        locked = steps >= 7 ? LOCK_CAP : (uint32_t)LOCK_BASE << steps;
        if (locked > LOCK_CAP) locked = LOCK_CAP;
        e->until = now + locked;
        e->reported = false;
    }
    arch_irq_restore(f);
    return locked;
}

void sshd_lockout_clear(uint32_t addr)
{
    irq_state_t f = arch_irq_save();
    struct lock_entry *e = lock_find(addr, now_s());
    if (e) e->fails = 0;
    arch_irq_restore(f);
}
