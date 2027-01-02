/* System apps updated on their own (docs/system/app-kernel-split.md, include/sysapp.h).
 *
 * A system app runs without the sandbox and the data partition is writable, so nothing there is trusted for having
 * been installed: every start checks the signature of app.sys, and every page read from app.elf is checked against
 * the sums the signature covers, kept in kernel memory. There is at most one updated copy of an app, which an update
 * replaces. One that fails any check is not run; the factory copy in the system image is always there.
 *
 * The floor: a signed record may say that versions below some number are unsafe. The highest floor ever installed
 * is kept, no updated copy below it runs, and nobody goes back to a factory copy below it. The factory copy still
 * runs when the updated one cannot: an app is never made unavailable.
 *
 * A build trusts updates only with a release key (PKG_PUBKEY) or, for development, with SYSAPP_TEST=1. */
#include "proc.h"
#include "pagecache.h"
#include "page.h"
#include "sysapp.h"
#include "c3os_abi.h"
#include "pkg.h"
#include "sha256.h"
#include "vfs.h"
#include "../fs/vfs_locked.h"
#include "ksync.h"
#include "c3os.h"
#include "notify.h"
#include "../fs/fsdrv.h"
#include "monocypher-ed25519.h"

#define PATH_LEN     96
#define CRASH_LIMIT  3              /* so many crashes soon after the start, and the copy is not run */
#define CRASH_SOON   10000u         /* ms */
#define ID_UPDATED   (3ull << 62)   /* cache identities no inode and no program of the image has */

/* The programs that are updated on their own, with the version of their factory copy (generated from
 * rust/c3apps/updatable.conf), and SYSAPP_UPDATES: does this build run updated copies at all? */
static const struct { const char *id; uint32_t version; } updatable[] = {
#include "updatable.inc"
};
#define UPDATABLE ((int)(sizeof(updatable) / sizeof(updatable[0])))
#include "updatable_on.h"

/* What this boot has seen of the copies of one app, forgotten at a restart: versions that cannot be used (a page
 * that does not match or cannot be read, a program that cannot be loaded; 0: none), and crashes. Crashes count for
 * the user who had them: what one user's files do to an app does not take it from the others. */
#define CRASH_USERS 4               /* users counted at once for one app; the one with fewest makes room */
struct user_crashes { uint32_t version; uint16_t uid; uint8_t count; };
static struct { struct user_crashes user[CRASH_USERS]; uint32_t broken[2]; } seen[UPDATABLE];

/* One at a time: choosing and opening a copy, installing, going back. So a copy is never judged while it is being
 * replaced. Not taken by the page reads, which run under the file system's lock. */
static struct rmutex gate = RMUTEX_INIT;
/* The task that is writing SYSAPP_ROOT now (under gate): the file system refuses every other (fs/vfs.c) */
static struct task *writer;
static uint32_t writer_serial;      /* a task's slot is used again: the serial says which task it was */

bool sysapp_writing(void) { return writer == current_task && writer_serial == current_task->serial; }

static void mark_broken(int idx, uint32_t version)
{
    if (seen[idx].broken[0] == version) return;
    seen[idx].broken[1] = seen[idx].broken[0];
    seen[idx].broken[0] = version;
}

static int find(const char *id)
{
    for (int i = 0; i < UPDATABLE; i++) if (!strcmp(updatable[i].id, id)) return i;
    return -1;
}

static void path_of(char *out, const char *dir, const char *file)
{
    ksnprintf(out, PATH_LEN, "%s/%s", dir, file);
}

static int read_all(int fd, void *buf, uint32_t n)
{
    for (uint32_t done = 0; done < n; ) {
        int r = vfs_read(fd, (uint8_t *)buf + done, n - done);
        if (r <= 0) return -1;
        done += (uint32_t)r;
    }
    return 0;
}

/* app.sys of the folder `dir`, whole, in *all (kmalloc'd, the caller's). 0 or PKG_E_*. */
static int load_record(const char *dir, uint8_t **all, uint32_t *len)
{
    char path[PATH_LEN];
    struct vstat st;
    path_of(path, dir, SYSAPP_RECORD);
    int found = vfs_stat(path, &st);
    if (found == VE_NOENT) return PKG_E_NOTFOUND;
    if (found) return PKG_E_IO;
    if (st.type != VT_FILE) return PKG_E_FORMAT;
    uint32_t most = sizeof(struct sysapp_record) + (SYSAPP_MAX_SIZE / SYSAPP_PAGE) * 32 + SYSAPP_SIG_LEN;
    if (st.size < sizeof(struct sysapp_record) + SYSAPP_SIG_LEN || st.size > most) return PKG_E_FORMAT;
    *len = (uint32_t)st.size;
    if (!(*all = kmalloc(*len))) return PKG_E_NOMEM;
    int r = PKG_E_IO, fd = vfs_open(path, VO_READ);
    if (fd >= 0) {
        if (!read_all(fd, *all, *len)) r = 0;
        vfs_close(fd);
    }
    if (r) kfree(*all);
    return r;
}

/* Is this a record of `id` that this kernel may run: its form, the signature by a vendor key, and with `approved`
 * the SHA-256 of all of it? *h is its header. 0 or PKG_E_*. */
static int check_record(const uint8_t *all, uint32_t len, const char *id, const uint8_t *approved, struct sysapp_record *h)
{
    struct sha256 s;
    if (approved) {
        uint8_t d[32];
        sha256_init(&s);
        sha256_update(&s, all, len);
        sha256_final(&s, d);
        if (memcmp(d, approved, 32)) return PKG_E_SIGNATURE;
    }
    uint32_t signed_len = len - SYSAPP_SIG_LEN;
    memcpy(h, all, sizeof(*h));
    uint64_t pages = (h->size + SYSAPP_PAGE - 1) / SYSAPP_PAGE;
    if (memcmp(h->magic, SYSAPP_MAGIC, 8) || h->format != 1 || h->header_size != sizeof(*h) || h->flags ||
        !h->size || h->size > SYSAPP_MAX_SIZE || signed_len != sizeof(*h) + pages * 32 || h->floor > h->version) return PKG_E_FORMAT;
    for (unsigned i = 0; i < sizeof(h->reserved); i++) if (h->reserved[i]) return PKG_E_FORMAT;
    uint8_t msg[sizeof(SYSAPP_SIGN_PURPOSE) + 32];
    memcpy(msg, SYSAPP_SIGN_PURPOSE, sizeof(SYSAPP_SIGN_PURPOSE));
    sha256_init(&s);
    sha256_update(&s, all, signed_len);
    sha256_final(&s, msg + sizeof(SYSAPP_SIGN_PURPOSE));
    bool good = false;
    for (int i = 0; i < pkg_key_count && !good; i++)
        good = pkg_keys[i].vendor && !crypto_ed25519_check(all + signed_len, pkg_keys[i].pub, msg, sizeof(msg));
    if (!good) return PKG_E_SIGNATURE;
    if (h->id[sizeof(h->id) - 1] || strcmp(h->id, id)) return PKG_E_ID;
    if (h->arch != (uint32_t)pkg_native_arch()) return PKG_E_ARCH;
    return h->abi < C3_ABI_OLDEST || h->abi > C3_ABI_VERSION ? PKG_E_EXEC : 0;
}

/* The record of the copy in `dir`, checked. *sums (kmalloc'd, the caller's) are its page sums. 0 or PKG_E_*. */
static int read_record(const char *dir, const char *id, struct sysapp_record *h, uint8_t **sums)
{
    uint8_t *all;
    uint32_t len;
    int r = load_record(dir, &all, &len);
    if (r) return r;
    r = check_record(all, len, id, NULL, h);
    if (!r) {
        memmove(all, all + sizeof(*h), len - SYSAPP_SIG_LEN - sizeof(*h));     /* the sums alone, in the same memory */
        *sums = all;
    } else kfree(all);
    return r;
}

/* ---- a checked copy as a source of the page cache ---- */
struct copy_source { void *map; uint64_t size; int idx; uint32_t version; uint8_t *sums; };

/* struct pgsource: under the file system's lock; off is on a page, buf holds n bytes in whole pages */
static int copy_pread(void *ctx, uint64_t off, void *buf, uint32_t n)
{
    struct copy_source *c = ctx;
    if (!c->map) return VE_IO;                  /* the file system is gone */
    if (off >= c->size) return 0;
    uint32_t len = c->size - off < n ? (uint32_t)(c->size - off) : n, whole = (uint32_t)PAGE_ALIGN(len);
    if (fsd_pread(c->map, off, buf, len) != (int)len) {
        kprintf("[sysupdate] %s: an updated copy cannot be read\n", updatable[c->idx].id);
        mark_broken(c->idx, c->version);
        return VE_IO;
    }
    memset((uint8_t *)buf + len, 0, whole - len);
    if (!sysimg_sums_match(c->sums, off, buf, whole)) {
        kprintf("[sysupdate] %s: an updated copy does not match its signed checksums\n", updatable[c->idx].id);
        mark_broken(c->idx, c->version);                        /* this copy is not run again */
        return VE_IO;
    }
    return (int)len;
}

static void copy_release(void *ctx)
{
    struct copy_source *c = ctx;
    if (c->map) fsd_close(c->map);
    kfree(c->sums);
    kfree(c);
}

/* The driver frees its handles with the unmount */
static void copy_unmounted(void *ctx) { ((struct copy_source *)ctx)->map = NULL; }

static const struct pgsource copy_pages = { .pread = copy_pread, .release = copy_release, .unmounted = copy_unmounted };

/* A handle on the file for the page cache, which keeps the file however it is renamed or removed. The handle is
 * read with fsd_pread(), past the cache: what write() has left there goes to the driver first. PKG_E_BUSY: it could
 * not, which says nothing about the copy. */
static int map_handle(const char *path, uint64_t size, void **map)
{
    int fd = vfs_open(path, VO_READ);
    if (fd < 0) return PKG_E_IO;
    int mode = 0, r = PKG_E_IO;
    struct fsd_info info;
    vfs_lock();
    void *h = vfsl_file(fd, &mode);
    if (h && fsd_file_id(h) && pagecache_wb_file(fsd_file_id(h))) r = PKG_E_BUSY;
    else if (h && fsd_file_id(h) && !fsd_map_open(map, h)) {
        if (!fsd_fstat(*map, &info) && info.size == size) r = 0;
        else fsd_close(*map);
    }
    vfs_unlock();
    vfs_close(fd);
    return r;
}

/* One number of an app's folder (`highest` version installed, `floor`): 0 if there is none, UINT32_MAX if there is
 * one that cannot be read, which refuses rather than allows. */
static uint32_t read_number(const char *id, const char *name)
{
    char path[PATH_LEN];
    struct vstat st;
    uint32_t v = 0;
    ksnprintf(path, sizeof(path), "%s/%s/%s", SYSAPP_ROOT, id, name);
    int r = vfs_stat(path, &st);
    if (r == VE_NOENT) return 0;
    int fd = r ? -1 : vfs_open(path, VO_READ);
    if (fd < 0 || read_all(fd, &v, sizeof(v))) v = UINT32_MAX;
    if (fd >= 0) vfs_close(fd);
    return v;
}

static bool is_broken(int idx, uint32_t version) { return version == seen[idx].broken[0] || version == seen[idx].broken[1]; }
static bool keeps_crashing(int idx, uint32_t version)
{
    for (int i = 0; i < CRASH_USERS; i++) {
        const struct user_crashes *u = &seen[idx].user[i];
        if (u->version == version && u->uid == current_task->uid && u->count >= CRASH_LIMIT) return true;
    }
    return false;
}

/* for the installer, which runs as root: has any user seen this version crash too often? */
static bool crashes_for_anyone(int idx, uint32_t version)
{
    for (int i = 0; i < CRASH_USERS; i++)
        if (seen[idx].user[i].version == version && seen[idx].user[i].count >= CRASH_LIMIT) return true;
    return false;
}

/* <SYSAPP_ROOT>/<id>/current: the one updated copy */
static void copy_dir(char *out, const char *id)
{
    ksnprintf(out, PATH_LEN, "%s/%s/current", SYSAPP_ROOT, id);
}

/* The floor in force: the one kept, and what the record in place says itself, should the file be lost */
static uint32_t floor_of(const char *id)
{
    uint32_t floor = read_number(id, "floor");
    char dir[PATH_LEN];
    copy_dir(dir, id);
    struct sysapp_record h;
    uint8_t *sums;
    int r = read_record(dir, id, &h, &sums);
    if (r == PKG_E_IO || r == PKG_E_NOMEM) return UINT32_MAX;           /* unknown: the updated copy does not run */
    if (!r) {
        kfree(sums);
        if (h.floor > floor) floor = h.floor;
    }
    return floor;
}

/* May the copy in `dir` run, as far as its record says? *h and *sums as of read_record(). */
static int acceptable(const char *dir, int idx, uint32_t floor, struct sysapp_record *h, uint8_t **sums)
{
    int r = read_record(dir, updatable[idx].id, h, sums);
    if (r) return r;
    /* a system update that brings a newer factory copy wins, and an old signed copy cannot replace it */
    if (h->version <= updatable[idx].version || h->version < floor) r = PKG_E_DOWNGRADE;
    else if (is_broken(idx, h->version)) r = PKG_E_SIGNATURE;
    if (r) kfree(*sums);
    return r;
}

/* Does a start take the updated copy? Then *h and *sums are its record. One that keeps crashing is passed over,
 * unless that would mean a factory copy below the floor. */
static bool choose(int idx, struct sysapp_record *h, uint8_t **sums, bool report)
{
    const char *id = updatable[idx].id;
    uint32_t floor = floor_of(id);
    char dir[PATH_LEN];
    copy_dir(dir, id);
    int r = acceptable(dir, idx, floor, h, sums);
    if (!r && updatable[idx].version >= floor && keeps_crashing(idx, h->version)) {
        kfree(*sums);
        return false;
    }
    if (r && report && r != PKG_E_NOTFOUND) {
        kprintf("[sysupdate] %s: the updated copy is not used (%d)\n", id, r);
        if (updatable[idx].version < floor) kprintf("[sysupdate] %s: the factory copy is older than a security update\n", id);
    }
    return !r;
}

/* The pages of the copy in `dir` whose record is h with these sums */
static int open_copy(const char *dir, int idx, const struct sysapp_record *h, const uint8_t *sums, struct pgfile **out)
{
    const char *id = updatable[idx].id;
    size_t sums_len = (size_t)((h->size + SYSAPP_PAGE - 1) / SYSAPP_PAGE) * 32;
    struct copy_source *c = kmalloc_owner(sizeof(*c), OWNER_KERNEL);
    uint8_t *kept = c ? kmalloc_owner(sums_len, OWNER_KERNEL) : NULL;
    int r = kept ? 0 : PKG_E_NOMEM;
    char path[PATH_LEN];
    path_of(path, dir, SYSAPP_ELF);
    if (!r) {
        memcpy(kept, sums, sums_len);
        *c = (struct copy_source){ NULL, h->size, idx, h->version, kept };
        r = map_handle(path, h->size, &c->map);
    }
    if (r) {
        kfree(kept);
        kfree(c);
        return r;
    }
    /* One identity for one installed file: processes share its pages, and neither a reinstall nor another version
     * with the same program gets what an earlier file left in the cache */
    struct sha256 s;
    uint8_t d[32];
    uint64_t key;
    sha256_init(&s);
    sha256_update(&s, id, strlen(id) + 1);
    sha256_update(&s, kept, sums_len);
    uint64_t file = fsd_file_id(c->map);
    sha256_update(&s, &file, sizeof(file));
    sha256_update(&s, &h->version, sizeof(h->version));
    sha256_final(&s, d);
    memcpy(&key, d, sizeof(key));
    char shown[PATH_LEN];
    ksnprintf(shown, sizeof(shown), "/system/apps/%s", id);
    /* from here the cache owns c, also when it fails or has the file already */
    return pagecache_open_source(&copy_pages, c, ID_UPDATED | (key >> 2), shown, out) ? PKG_E_NOMEM : 0;
}

bool sysupdate_open(const char *id, struct pgfile **out, uint64_t *size, uint32_t *copy)
{
    *copy = 0;
    int idx = SYSAPP_UPDATES ? find(id) : -1;
    if (idx < 0) return false;
    bool found = false;
    rmutex_lock(&gate);
    struct sysapp_record h;
    uint8_t *sums;
    if (choose(idx, &h, &sums, true)) {
        char dir[PATH_LEN];
        copy_dir(dir, id);
        int r = open_copy(dir, idx, &h, sums, out);
        kfree(sums);
        if (!r) {
            *size = h.size;
            *copy = h.version;
            found = true;
        } else {
            kprintf("[sysupdate] %s: the updated copy cannot be opened (%d)\n", id, r);
            /* lack of memory, or a write-out that failed, says nothing about the copy */
            if (r != PKG_E_NOMEM && r != PKG_E_BUSY) mark_broken(idx, h.version);
        }
    }
    rmutex_unlock(&gate);
    return found;
}

void sysupdate_unloadable(const char *id, uint32_t version)
{
    int idx = find(id);
    if (idx < 0) return;
    kprintf("[sysupdate] %s: the updated copy cannot be loaded, the next start takes the factory one\n", id);
    mark_broken(idx, version);
}

void sysupdate_ended(struct proc *p, long code)
{
    /* a fault of the processor (not a signal somebody sent), or a panic: exit status 101 */
    if (!p->update_version || (!p->hw_fault && (code & 0xff) != 101) || millis() - p->started_ms > CRASH_SOON) return;
    int idx = find(p->app_id);
    if (idx < 0) return;
    struct user_crashes *u = &seen[idx].user[0];
    for (int i = 0; i < CRASH_USERS; i++) {
        struct user_crashes *at = &seen[idx].user[i];
        if (at->uid == p->uid && at->version == p->update_version) { u = at; break; }
        if (at->count < u->count) u = at;
    }
    if (u->uid != p->uid || u->version != p->update_version) *u = (struct user_crashes){ p->update_version, p->uid, 0 };
    if (u->count >= CRASH_LIMIT || ++u->count < CRASH_LIMIT) return;
    char text[96];
    ksnprintf(text, sizeof(text), "The update of %s keeps crashing. The version of the system is used until the next restart.",
              p->app_id);
    kprintf("[sysupdate] %s\n", text);
    notify_post_kind(NOTIFY_ERROR, "App update", text);
}

const char *sysapp_id_at(int i) { return SYSAPP_UPDATES && i >= 0 && i < UPDATABLE ? updatable[i].id : NULL; }

/* The version in the record of the updated copy, 0: no record that checks out */
static uint32_t version_of(const char *id)
{
    char dir[PATH_LEN];
    copy_dir(dir, id);
    struct sysapp_record h;
    uint8_t *sums;
    if (read_record(dir, id, &h, &sums)) return 0;
    kfree(sums);
    return h.version;
}

int sysapp_query(const char *id, struct sysapp_state *st)
{
    int idx = SYSAPP_UPDATES ? find(id) : -1;
    if (idx < 0) return PKG_E_ID;
    *st = (struct sysapp_state){ .factory = updatable[idx].version, .running = updatable[idx].version,
                                 .current = version_of(id),
                                 .highest = read_number(id, "highest"), .floor = floor_of(id) };
    struct sysapp_record h;
    uint8_t *sums;
    if (choose(idx, &h, &sums, false)) {
        st->running = h.version;
        kfree(sums);
    }
    return 0;
}

/* ---- installing and going back ---- */

/* app.elf of `from` written anew into `to`, every page compared with the signed sums on its way. A new file that
 * only the installer has ever had open for writing: what was in staging can change afterwards, this cannot. */
static int copy_program(const char *from, const char *to, const struct sysapp_record *h, const uint8_t *sums)
{
    char path[PATH_LEN];
    struct vstat st;
    path_of(path, from, SYSAPP_ELF);
    if (vfs_stat(path, &st) || st.type != VT_FILE || st.size != h->size) return PKG_E_SIGNATURE;
    uint8_t *page = kmalloc(SYSAPP_PAGE);
    if (!page) return PKG_E_NOMEM;
    int r = PKG_E_IO, in = vfs_open(path, VO_READ), out = -1;
    path_of(path, to, SYSAPP_ELF);
    if (in >= 0) out = vfs_open(path, VO_WRITE | VO_CREAT | VO_TRUNC);
    if (out >= 0) {
        r = 0;
        for (uint64_t off = 0; off < h->size && !r; off += SYSAPP_PAGE) {
            uint32_t len = h->size - off < SYSAPP_PAGE ? (uint32_t)(h->size - off) : SYSAPP_PAGE;
            memset(page + len, 0, SYSAPP_PAGE - len);
            if (read_all(in, page, len)) r = PKG_E_IO;
            else if (!sysimg_sums_match(sums, off, page, SYSAPP_PAGE)) r = PKG_E_SIGNATURE;
            /* what the loader would refuse at the first start is refused now */
            else if (!off && (r = pkg_check_elf(page, len, pkg_native_arch(), false))) break;
            else if (vfs_write(out, page, len) != (int)len) r = PKG_E_SPACE;
        }
        if (!r && vfs_fsync(out)) r = PKG_E_IO;
        vfs_close(out);
    }
    if (in >= 0) vfs_close(in);
    kfree(page);
    return r;
}

/* Is the copy in `dir` whole: a record that counts, and a program that matches it? */
static bool copy_intact(const char *dir, const char *id)
{
    struct sysapp_record h;
    uint8_t *sums, *page = kmalloc(SYSAPP_PAGE);
    if (!page || read_record(dir, id, &h, &sums)) { kfree(page); return false; }
    char path[PATH_LEN];
    struct vstat st;
    path_of(path, dir, SYSAPP_ELF);
    int fd = !vfs_stat(path, &st) && st.type == VT_FILE && st.size == h.size ? vfs_open(path, VO_READ) : -1;
    bool good = fd >= 0;
    for (uint64_t off = 0; good && off < h.size; off += SYSAPP_PAGE) {
        uint32_t len = h.size - off < SYSAPP_PAGE ? (uint32_t)(h.size - off) : SYSAPP_PAGE;
        memset(page + len, 0, SYSAPP_PAGE - len);
        good = !read_all(fd, page, len) && sysimg_sums_match(sums, off, page, SYSAPP_PAGE);
    }
    if (fd >= 0) vfs_close(fd);
    kfree(sums);
    kfree(page);
    return good;
}

static int save_number(const char *id, const char *name, uint32_t v)
{
    char path[PATH_LEN], tmp[PATH_LEN];
    ksnprintf(path, sizeof(path), "%s/%s/%s", SYSAPP_ROOT, id, name);
    ksnprintf(tmp, sizeof(tmp), "%s/%s/%s.new", SYSAPP_ROOT, id, name);
    int fd = vfs_open(tmp, VO_WRITE | VO_CREAT | VO_TRUNC);
    if (fd < 0) return PKG_E_IO;
    int r = vfs_write(fd, &v, sizeof(v)) == (int)sizeof(v) && !vfs_fsync(fd) ? 0 : PKG_E_IO;
    vfs_close(fd);
    return r || vfs_rename(tmp, path) ? PKG_E_IO : 0;
}

/* Remove a copy: its two files and the folder. What is not there is no error. */
static void remove_copy(const char *dir)
{
    char path[PATH_LEN];
    path_of(path, dir, SYSAPP_ELF);
    vfs_remove(path);
    path_of(path, dir, SYSAPP_RECORD);
    vfs_remove(path);
    vfs_remove(dir);
}

bool sysapp_protected(const char *abs)
{
    size_t n = sizeof(SYSAPP_ROOT) - 1;
    return !strncmp(abs, SYSAPP_ROOT, n) && (!abs[n] || abs[n] == '/');
}

/* The folders above it: removing or renaming one would take the copies along */
bool sysapp_parent(const char *abs) { return !strcmp(abs, "/data") || !strcmp(abs, "/data/system"); }

/* app.sys in `dir`, from the bytes that were checked */
static int write_record(const char *dir, const uint8_t *all, uint32_t len)
{
    char path[PATH_LEN];
    path_of(path, dir, SYSAPP_RECORD);
    int fd = vfs_open(path, VO_WRITE | VO_CREAT | VO_TRUNC);
    if (fd < 0) return PKG_E_IO;
    int r = vfs_write(fd, all, len) == (int)len && !vfs_fsync(fd) ? 0 : PKG_E_IO;
    vfs_close(fd);
    return r;
}

/* The new copy is put together in <app>/incoming, inside the protected folder, from the record as it was checked and
 * a checked copy of the program, and then takes the place of the updated copy that was there. Nothing of staging is
 * taken over as it is. */
static int install_record(int idx, const char *id, const char *staging, const uint8_t *all, uint32_t len,
                          const struct sysapp_record *h)
{
    char app[PATH_LEN], current[PATH_LEN], incoming[PATH_LEN];
    ksnprintf(app, sizeof(app), "%s/%s", SYSAPP_ROOT, id);
    path_of(current, app, "current");
    path_of(incoming, app, "incoming");

    /* Going back to the factory copy keeps the highest version installable again. What is in place already is not installed twice,
     * unless it cannot be used: then this repairs it. */
    uint32_t floor = floor_of(id), highest = read_number(id, "highest");
    if (floor == UINT32_MAX || highest == UINT32_MAX) return PKG_E_IO;
    if (h->version <= updatable[idx].version || h->version < highest || h->version < floor) return PKG_E_DOWNGRADE;
    if (h->version == version_of(id) && !is_broken(idx, h->version) && !crashes_for_anyone(idx, h->version) &&
        copy_intact(current, id)) return PKG_E_DOWNGRADE;

    vfs_mkdir("/data/system");          /* what exists already is fine: a later step reports what is wrong */
    vfs_mkdir(SYSAPP_ROOT);
    vfs_mkdir(app);
    remove_copy(incoming);              /* left by a power cut */
    if (vfs_mkdir_mode(incoming, 0755)) return PKG_E_IO;
    int r = write_record(incoming, all, len);
    if (!r) r = copy_program(staging, incoming, h, all + sizeof(*h));
    /* The two numbers first: a power cut after this may refuse more, never less. The floor in force is written
     * even when it comes from the record that is about to be removed, so that a lost floor file does not lower it. */
    uint32_t keep = h->floor > floor ? h->floor : floor;
    if (!r && keep > read_number(id, "floor")) r = save_number(id, "floor", keep);
    if (!r && h->version > highest) r = save_number(id, "highest", h->version);
    if (!r) {
        remove_copy(current);       /* a power cut from here to the rename leaves the factory copy */
        if (vfs_rename(incoming, current)) r = PKG_E_IO;
    }
    if (r) {
        remove_copy(incoming);
        return r;
    }
    memset(seen[idx].user, 0, sizeof(seen[idx].user));
    seen[idx].broken[0] = seen[idx].broken[1] = 0;
    return vfs_sync() ? PKG_E_IO : 0;
}

static int install(const char *id, const char *staging, const uint8_t *approved)
{
    if (current_task->uid != 0) return PKG_E_PERM;
    int idx = SYSAPP_UPDATES ? find(id) : -1;
    if (idx < 0) return PKG_E_ID;
    uint8_t *all;
    uint32_t len;
    int r = load_record(staging, &all, &len);
    if (r) return r;
    struct sysapp_record h;
    r = check_record(all, len, id, approved, &h);
    if (!r) r = install_record(idx, id, staging, all, len, &h);
    kfree(all);
    if (!r) remove_copy(staging);
    return r;
}

static int revert(const char *id)
{
    if (current_task->uid != 0) return PKG_E_PERM;
    int idx = SYSAPP_UPDATES ? find(id) : -1;
    if (idx < 0) return PKG_E_ID;
    char current[PATH_LEN];
    copy_dir(current, id);
    struct vstat st;
    if (vfs_stat(current, &st)) return PKG_E_NOTFOUND;
    uint32_t floor = floor_of(id);
    if (updatable[idx].version < floor) return PKG_E_DOWNGRADE;            /* never back below the floor */
    if (floor > read_number(id, "floor") && save_number(id, "floor", floor)) return PKG_E_IO;  /* the record goes */
    remove_copy(current);
    if (!vfs_stat(current, &st)) return PKG_E_IO;
    return vfs_sync() ? PKG_E_IO : 0;
}

int sysapp_install(const char *id, const char *staging, const uint8_t approved[32])
{
    rmutex_lock(&gate);
    writer = current_task;
    writer_serial = current_task->serial;
    int r = install(id, staging, approved);
    writer = NULL;
    rmutex_unlock(&gate);
    return r;
}

int sysapp_revert(const char *id)
{
    rmutex_lock(&gate);
    writer = current_task;
    writer_serial = current_task->serial;
    int r = revert(id);
    writer = NULL;
    rmutex_unlock(&gate);
    return r;
}
