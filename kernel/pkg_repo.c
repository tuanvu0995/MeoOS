/* The records of the package repositories a user added (include/pkg.h; docs/packages/repositories.md). A record says which
 * key speaks for a repository and which keys sign its packages, so writing one widens what can be installed: only
 * this file writes /data/repos (root's, mode 0700), and it takes an administrator's consent from the display
 * server's dialog, also from root.
 *
 * The kernel does not parse lists. It verifies the signature over the bytes, then looks up whole lines among the
 * header lines (before the first "package" line): key, next-key, signer, serial. Everything else in a list is for
 * the downloader, which has no privileges.
 *
 * /data/repos/<id>        the record: url=, key=, next=, serial=, removed=, signer= lines
 * /data/repos/<id>.list   the last list that was accepted
 * <id> is the fingerprint of the key the repository was added with: it stays when the key is changed. A removed
 * repository keeps its record (the highest serial with it), without signers in force. */
#include "kernel.h"
#include "ksync.h"
#include "vfs.h"
#include "pathbuf.h"
#include "session.h"
#include "sha256.h"
#include "pkg.h"
#include "monocypher-ed25519.h"
#include "pkg_internal.h"

#define REPOS_DIR   "/data/repos"
#define SIGN_PURPOSE "c3os-repository"          /* include/repo_list.h */
#define RECORD_BYTES 1024
#define LINE_MAX 320
#define REPO_NAME 32                            /* REPO_NAME_MAX of include/repo_list.h */

static struct rmutex lock = RMUTEX_INIT;

struct record {
    char url[PKG_REPO_URL_MAX];
    uint8_t key[32], next[32];
    bool has_next, removed;
    uint32_t serial;
    int nsigners;
    uint8_t signer[PKG_REPO_SIGNERS][32];
};

static void record_path(char *out, const char *id, const char *suffix)
{
    ksnprintf(out, VPATH_MAX, "%s/%s%s", REPOS_DIR, id, suffix);
}

static bool id_ok(const char *id)
{
    size_t n = 0;
    for (; id[n]; n++)
        if (!((id[n] >= '0' && id[n] <= '9') || (id[n] >= 'a' && id[n] <= 'f')) || n >= PKG_REPO_ID_MAX - 1) return false;
    return n == PKG_REPO_ID_MAX - 1;
}

static int put_file(const char *path, const void *data, size_t n)
{
    PATH_BUF(tmp);
    if (!tmp) return PKG_E_NOMEM;
    ksnprintf(tmp, VPATH_MAX, "%s.tmp", path);
    int fd = vfs_open(tmp, VO_WRITE | VO_CREAT | VO_TRUNC);
    if (fd < 0) return PKG_E_IO;
    bool ok = vfs_write(fd, data, (uint32_t)n) == (int)n;
    ok = vfs_close(fd) >= 0 && ok;
    if (ok && !vfs_rename(tmp, path)) return PKG_OK;
    vfs_remove(tmp);
    return PKG_E_IO;
}

static int get_record(const char *id, struct record *r)
{
    char text[RECORD_BYTES];
    PATH_BUF(path);
    if (!path) return PKG_E_NOMEM;
    if (!id_ok(id)) return PKG_E_NOTFOUND;
    record_path(path, id, "");
    int fd = vfs_open(path, VO_READ);
    if (fd < 0) return fd == VE_NOENT ? PKG_E_NOTFOUND : PKG_E_IO;
    int n = vfs_read(fd, text, sizeof(text) - 1);
    vfs_close(fd);
    if (n <= 0) return PKG_E_IO;
    text[n] = 0;
    memset(r, 0, sizeof(*r));
    for (char *line = text, *end; (end = strchr(line, '\n')) != NULL; line = end + 1) {
        *end = 0;
        char *v = strchr(line, '=');
        if (!v) continue;
        *v++ = 0;
        if (!strcmp(line, "url")) strlcpy(r->url, v, sizeof(r->url));
        else if (!strcmp(line, "key")) pkg_key_parse(v, r->key);
        else if (!strcmp(line, "next")) r->has_next = pkg_key_parse(v, r->next);
        else if (!strcmp(line, "removed")) r->removed = v[0] == '1';
        else if (!strcmp(line, "serial")) { for (; *v >= '0' && *v <= '9'; v++) r->serial = r->serial * 10 + (uint32_t)(*v - '0'); }
        else if (!strcmp(line, "signer") && r->nsigners < PKG_REPO_SIGNERS)
            r->nsigners += pkg_key_parse(v, r->signer[r->nsigners]);
    }
    return PKG_OK;
}

static int set_record(const char *id, const struct record *r)
{
    char text[RECORD_BYTES], hex[65];
    PATH_BUF(path);
    if (!path) return PKG_E_NOMEM;
    pkg_key_hex(r->key, hex);
    int n = ksnprintf(text, sizeof(text), "url=%s\nkey=%s\nserial=%u\nremoved=%u\n", r->url, hex, (unsigned)r->serial, r->removed);
    if (r->has_next) { pkg_key_hex(r->next, hex); n += ksnprintf(text + n, sizeof(text) - (size_t)n, "next=%s\n", hex); }
    for (int i = 0; i < r->nsigners; i++) {
        pkg_key_hex(r->signer[i], hex);
        n += ksnprintf(text + n, sizeof(text) - (size_t)n, "signer=%s\n", hex);
    }
    record_path(path, id, "");
    return put_file(path, text, (size_t)n);
}

/* ---- the lines of a list ---- */

/* The next header line "<word> <value>" at or after *at: false at the first "package" line, at the end, or at a
 * line that is too long */
static bool header_line(const char *list, size_t n, size_t *at, const char *word, char value[LINE_MAX])
{
    size_t w = strlen(word);
    while (*at < n) {
        const char *line = list + *at;
        size_t len = 0;
        while (*at + len < n && line[len] != '\n') len++;
        if (*at + len >= n || len >= LINE_MAX || (len > 8 && !memcmp(line, "package ", 8))) return false;
        *at += len + 1;
        if (len > w + 1 && !memcmp(line, word, w) && line[w] == ' ') {
            memcpy(value, line + w + 1, len - w - 1);
            value[len - w - 1] = 0;
            return true;
        }
    }
    return false;
}

/* What the kernel takes from a list: its key, next key, signers and serial */
static int read_lines(const char *list, size_t n, struct record *r)
{
    char v[LINE_MAX];
    size_t at = 0;
    if (!header_line(list, n, &at, "key", v) || strlen(v) != 64 || !pkg_key_parse(v, r->key)) return PKG_E_REPO_LIST;
    at = 0;
    r->has_next = header_line(list, n, &at, "next-key", v);
    if (r->has_next && (strlen(v) != 64 || !pkg_key_parse(v, r->next))) return PKG_E_REPO_LIST;
    r->nsigners = 0;
    for (at = 0; header_line(list, n, &at, "signer", v); r->nsigners++)
        if (r->nsigners == PKG_REPO_SIGNERS || strlen(v) != 64 || !pkg_key_parse(v, r->signer[r->nsigners])) return PKG_E_REPO_LIST;
    at = 0;
    if (!r->nsigners || !header_line(list, n, &at, "serial", v)) return PKG_E_REPO_LIST;
    uint64_t serial = 0;
    for (const char *c = v; *c; c++) {
        if (*c < '0' || *c > '9' || serial > 0xffffffffu) return PKG_E_REPO_LIST;
        serial = serial * 10 + (uint64_t)(*c - '0');
    }
    if (!serial || serial > 0xffffffffu) return PKG_E_REPO_LIST;
    r->serial = (uint32_t)serial;
    return PKG_OK;
}

static bool signature_ok(const char *list, size_t n, const uint8_t sig[64], const uint8_t key[32])
{
    uint8_t msg[sizeof(SIGN_PURPOSE) + 32];
    struct sha256 s;
    memcpy(msg, SIGN_PURPOSE, sizeof(SIGN_PURPOSE));
    sha256_init(&s);
    sha256_update(&s, list, n);
    sha256_final(&s, msg + sizeof(SIGN_PURPOSE));
    return !crypto_ed25519_check(sig, key, msg, sizeof(msg));
}

/* The administrator's consent for one action about these bytes of the repository at `url` (include/session.h);
 * word: the repository's id for new signers, the app's id for an install, else NULL; name: the repository's, as the
 * window showed it, NULL for an install */
static bool consented(const char *action, const void *what, size_t n, const char *word, const char *url,
                      const char *name)
{
    struct sha256 s;
    uint8_t d[32];
    char target[SESSION_ADMIN_TARGET_MAX] = "sha256:";
    sha256_init(&s);
    sha256_update(&s, what, n);
    sha256_final(&s, d);
    pkg_key_hex(d, target + 7);
    ksnprintf(target + 71, sizeof(target) - 71, "%s%s %s%s%s", word ? " " : "", word ? word : "", url,
              name ? " " : "", name ? name : "");
    return session_admin_use(action, target) == 1;
}

/* The name a list gives its repository. false: none, or longer than a name may be. */
static bool list_name(const char *list, size_t n, char name[REPO_NAME])
{
    char v[LINE_MAX];
    size_t at = 0;
    if (!header_line(list, n, &at, "name", v) || strlen(v) >= REPO_NAME) return false;
    strlcpy(name, v, REPO_NAME);
    return true;
}

/* The name of an added repository, from the start of its stored list */
static void stored_name(const char *id, char name[REPO_NAME])
{
    char head[LINE_MAX];
    PATH_BUF(path);
    if (!path) return;
    record_path(path, id, ".list");
    int fd = vfs_open(path, VO_READ);
    int n = fd < 0 ? 0 : vfs_read(fd, head, sizeof(head));
    if (fd >= 0) vfs_close(fd);
    if (n <= 0 || !list_name(head, (size_t)n, name)) name[0] = 0;
}

static void id_of(const uint8_t key[32], char id[PKG_REPO_ID_MAX])
{
    struct sha256 s;
    uint8_t d[32];
    char hex[65];
    sha256_init(&s);
    sha256_update(&s, key, 32);
    sha256_final(&s, d);
    pkg_key_hex(d, hex);
    strlcpy(id, hex, PKG_REPO_ID_MAX);
}

/* The record, kept or removed, of a repository that `key` speaks for: by the id the key gives, or as its current
 * or announced key. So a repository that changed its key is still the same one, with its highest serial, after it
 * was removed and added again. */
static bool find_record(const uint8_t key[32], char id[PKG_REPO_ID_MAX], struct record *out)
{
    struct vdirent de;
    bool found = false;
    id_of(key, id);
    if (!get_record(id, out)) return true;
    int d = vfs_opendir(REPOS_DIR);
    while (d >= 0 && !found && vfs_readdir(d, &de) == 1)
        if (de.type == VT_FILE && id_ok(de.name) && !get_record(de.name, out) &&
            (!memcmp(out->key, key, 32) || (out->has_next && !memcmp(out->next, key, 32)))) {
            strlcpy(id, de.name, PKG_REPO_ID_MAX);
            found = true;
        }
    if (d >= 0) vfs_close(d);
    return found;
}

static int get_locked(int index, struct pkg_repo *out)
{
    struct vdirent de;
    struct record r;
    int d = vfs_opendir(REPOS_DIR), found = PKG_E_NOTFOUND;
    while (d >= 0 && found && vfs_readdir(d, &de) == 1) {
        if (de.type != VT_FILE || !id_ok(de.name) || get_record(de.name, &r) || r.removed || index--) continue;
        memset(out, 0, sizeof(*out));
        strlcpy(out->id, de.name, sizeof(out->id));
        strlcpy(out->url, r.url, sizeof(out->url));
        id_of(r.key, out->key);
        out->serial = r.serial;
        found = PKG_OK;
    }
    if (d >= 0) vfs_close(d);
    return found;
}

static int count_repos(void)
{
    struct pkg_repo tmp;
    int n = 0;
    while (get_locked(n, &tmp) == PKG_OK) n++;
    return n;
}

static int add_locked(const char *url, const char *list, size_t n, const uint8_t sig[64])
{
    struct record r, old;
    char id[PKG_REPO_ID_MAX], name[REPO_NAME];
    PATH_BUF(path);
    if (!path) return PKG_E_NOMEM;
    memset(&r, 0, sizeof(r));
    if (strlen(url) >= sizeof(r.url) || (strncmp(url, "https://", 8) && url[0] != '/')) return PKG_E_REPO;
    for (const char *c = url; *c; c++) if (*c < 0x21 || *c > 0x7e) return PKG_E_REPO;
    int e = read_lines(list, n, &r);
    if (e) return e;
    if (!signature_ok(list, n, sig, r.key)) return PKG_E_REPO_LIST;
    for (int i = 0; i < r.nsigners; i++)                        /* a key of the system is not somebody else's */
        for (int k = 0; k < pkg_key_count; k++)
            if (!memcmp(r.signer[i], pkg_keys[k].pub, 32)) return PKG_E_REPO;
    strlcpy(r.url, url, sizeof(r.url));
    bool known = find_record(r.key, id, &old);
    if (known && !old.removed) return PKG_E_REPO;               /* added already */
    if (known && r.serial < old.serial) return PKG_E_REPO_LIST; /* also after it was removed */
    if (count_repos() >= PKG_REPOS_MAX) return PKG_E_LIMIT;
    if (!list_name(list, n, name)) return PKG_E_REPO_LIST;
    if (!consented("repo-add", r.key, 32, NULL, r.url, name)) return PKG_E_PERM;
    vfs_mkdir("/data");
    int made = vfs_mkdir_mode(REPOS_DIR, 0700);
    if (made && made != VE_EXIST) return PKG_E_IO;
    record_path(path, id, ".list");
    e = put_file(path, list, n);
    if (!e) e = set_record(id, &r);
    return e ? e : vfs_sync() ? PKG_E_IO : PKG_OK;
}

static int update_locked(const char *id, const char *list, size_t n, const uint8_t sig[64])
{
    struct record r, have;
    PATH_BUF(path);
    if (!path) return PKG_E_NOMEM;
    memset(&r, 0, sizeof(r));
    int e = get_record(id, &have);
    if (e) return e;
    if (have.removed) return PKG_E_NOTFOUND;
    if ((e = read_lines(list, n, &r)) != PKG_OK) return e;
    if (memcmp(r.key, have.key, 32) && !(have.has_next && !memcmp(r.key, have.next, 32))) return PKG_E_REPO;
    if (!signature_ok(list, n, sig, r.key) || r.serial < have.serial) return PKG_E_REPO_LIST;
    if (r.nsigners != have.nsigners || memcmp(r.signer, have.signer, (size_t)r.nsigners * 32)) {
        for (int i = 0; i < r.nsigners; i++)
            for (int k = 0; k < pkg_key_count; k++)
                if (!memcmp(r.signer[i], pkg_keys[k].pub, 32)) return PKG_E_REPO;
        char name[REPO_NAME];
        stored_name(id, name);
        if (!consented("repo-signers", r.signer, (size_t)r.nsigners * 32, id, have.url, name)) return PKG_E_PERM;
    }
    strlcpy(r.url, have.url, sizeof(r.url));
    record_path(path, id, ".list");
    e = put_file(path, list, n);
    if (!e) e = set_record(id, &r);
    return e ? e : vfs_sync() ? PKG_E_IO : PKG_OK;
}

static int remove_locked(const char *id)
{
    struct record r;
    PATH_BUF(path);
    if (!path) return PKG_E_NOMEM;
    int e = get_record(id, &r);
    if (e) return e;
    if (r.removed) return PKG_E_NOTFOUND;
    char name[REPO_NAME];
    stored_name(id, name);
    if (!consented("repo-remove", r.key, 32, NULL, r.url, name)) return PKG_E_PERM;
    r.removed = true;                   /* key, next and serial stay: how it is known again */
    r.nsigners = 0;
    e = set_record(id, &r);
    record_path(path, id, ".list");
    vfs_remove(path);
    return e ? e : vfs_sync() ? PKG_E_IO : PKG_OK;
}

/* The records are root's: the calls run with root's rights whoever asked, after the checks above. */
#define AS_ROOT(r, expr) do { \
        uint16_t was = current_task->uid; \
        rmutex_lock(&lock); \
        current_task->uid = 0; \
        (r) = (expr); \
        current_task->uid = was; \
        rmutex_unlock(&lock); \
    } while (0)

int pkg_repo_get(int index, struct pkg_repo *out)
{
    int r;
    AS_ROOT(r, get_locked(index, out));
    return r;
}

int pkg_repo_add(const char *url, const char *list, size_t n, const uint8_t sig[64])
{
    int r;
    AS_ROOT(r, add_locked(url, list, n, sig));
    return r;
}

int pkg_repo_update(const char *id, const char *list, size_t n, const uint8_t sig[64])
{
    int r;
    AS_ROOT(r, update_locked(id, list, n, sig));
    return r;
}

int pkg_repo_remove(const char *id)
{
    int r;
    AS_ROOT(r, remove_locked(id));
    return r;
}

static int text_locked(const char *id, char *out, size_t max)
{
    struct record r;
    PATH_BUF(path);
    if (!path) return PKG_E_NOMEM;
    int e = get_record(id, &r);
    if (e || r.removed) return PKG_E_NOTFOUND;
    record_path(path, id, ".list");
    int fd = vfs_open(path, VO_READ);
    if (fd < 0) return PKG_E_IO;
    size_t got = 0;
    int k = 0;
    while (got < max && (k = vfs_read(fd, out + got, (uint32_t)(max - got))) > 0) got += (size_t)k;
    vfs_close(fd);
    return k < 0 ? PKG_E_IO : (int)got;
}

int pkg_repo_text(const char *id, char *out, size_t max)
{
    int r;
    AS_ROOT(r, text_locked(id, out, max));
    return r;
}

static int signers_locked(const char *id, uint8_t signer[PKG_REPO_SIGNERS][32])
{
    struct record r;
    int e = get_record(id, &r);
    if (e || r.removed) return PKG_E_NOTFOUND;
    memcpy(signer, r.signer, (size_t)r.nsigners * 32);
    return r.nsigners;
}

/* Has an administrator approved installing app from repository id? (Root needs none.) */
static int approved_locked(const char *id, const char *app, uint32_t vcode, const char *lib, const char *name)
{
    struct record r;
    char word[2 * PKG_ID_MAX + 12];
    if (get_record(id, &r) || r.removed) return PKG_E_NOTFOUND;
    ksnprintf(word, sizeof(word), "%s %u %s", app, (unsigned)vcode, lib[0] ? lib : "-");
    return consented("repo-install", r.key, 32, word, r.url, name) ? PKG_OK : PKG_E_PERM;
}

int pkg_repo_approved(const char *id, const char *app, uint32_t vcode, const char *lib, const char *name)
{
    int r;
    AS_ROOT(r, approved_locked(id, app, vcode, lib, name));
    return r;
}

int pkg_repo_signers(const char *id, uint8_t signer[PKG_REPO_SIGNERS][32])
{
    int r;
    AS_ROOT(r, signers_locked(id, signer));
    return r;
}
