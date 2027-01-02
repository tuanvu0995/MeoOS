/* The codec add-on (docs/packages/codecs.md): FFmpeg and what it loads, Debian's own files, in PKG_CODECS_DIR. The program
 * that downloads and unpacks them (rust/pkgcore, in the Software app) runs as the user and is not trusted: what may be installed is
 * decided here, from the pinned list compiled into the image (codecs/ffmpeg63-<arch>.list). Every file of the list
 * is copied from the folder the program prepared into a folder only root can write, and hashed while it is copied,
 * so what is checked is what is installed. The new folder gets its name with one rename, complete or not at all; an
 * older one is moved aside just before and deleted after. What a power cut leaves is put right at boot.
 *
 * A second list (codecs/gstlibav-<arch>.list) is GStreamer's FFmpeg plugin and what it loads. It is wanted only
 * where the browser's engine, the library package that brings GStreamer, is installed, and goes into the same
 * folder. The version of an install that has it ends in "+<version of that list>". */
#include "kernel.h"
#include "ksync.h"
#include "vfs.h"
#include "session.h"
#include "sha256.h"
#include "pkg.h"

#define ROOT_DIR     PKG_CODECS_DIR "/" PKG_CODECS_NAME
#define STAGING_DIR  PKG_CODECS_DIR "/.staging-" PKG_CODECS_NAME
#define OLD_DIR      PKG_CODECS_DIR "/.old-" PKG_CODECS_NAME
#define TRASH_DIR    PKG_CODECS_DIR "/.trash-" PKG_CODECS_NAME
#define COPY_BUF     (64 * 1024)
#define NAME_LEN     64
#define VERSION_LEN  32                 /* struct pkg_codecs */
/* the browser's engine is installed where this file is */
#define ENGINE_INFO  PKG_APPS_DIR "/webkit/" PKG_INFO_NAME
/* how long after the administrator's consent the downloaded files may still be handed in */
#define APPROVAL_MS  (60u * 60 * 1000)

/* the lists, as the build put them into the image (tools/c3pkg/c3pkg.mk); empty on an architecture without them */
extern const char codecs_list[], codecs_list_end[];
extern const char codecs_gst_list[], codecs_gst_list_end[];

/* One list, and how many to read: the add-on alone, or with the engine's plugin */
static const struct { const char *start, *end; } lists[] = {
    { codecs_list, codecs_list_end },
    { codecs_gst_list, codecs_gst_list_end },
};
#define PARTS(gst) ((gst) ? 2 : 1)

static struct rmutex codecs_lock = RMUTEX_INIT;
/* who may hand in files: the task that got the consent */
static struct { int task; uint32_t serial, until; bool set; } approved;

/* ---- the list ---- */

/* The next word of a line into out (NULL: only skipped). false at the end of the line or when it does not fit. */
static bool word(const char **at, const char *end, char *out, size_t max)
{
    size_t n = 0;
    while (*at < end && **at == ' ') (*at)++;
    for (; *at < end && **at != ' ' && **at != '\n'; (*at)++, n++)
        if (out) {
            if (n + 1 >= max) return false;
            out[n] = **at;
        }
    if (out) out[n] = 0;
    return n > 0;
}

/* The next line that starts with key: at is left after the key. false: there is none. */
static bool next_line(const char **line, const char *end, const char *key, const char **at)
{
    size_t n = strlen(key);
    while (*line < end) {
        const char *p = *line, *q = p;
        while (q < end && *q != '\n') q++;
        *line = q < end ? q + 1 : q;
        if ((size_t)(q - p) > n && !strncmp(p, key, n) && p[n] == ' ') { *at = p + n; return true; }
    }
    return false;
}

static uint64_t number(const char *s)
{
    uint64_t v = 0;
    for (; *s >= '0' && *s <= '9'; s++) v = v * 10 + (uint64_t)(*s - '0');
    return v;
}

static bool part_version(int part, char *out, size_t max)
{
    const char *line = lists[part].start, *at;
    return next_line(&line, lists[part].end, "version", &at) && word(&at, lists[part].end, out, max);
}

/* The version of an install: "<add-on>", or "<add-on>+<plugin>". false: there is no such list. */
static bool list_version(char out[VERSION_LEN], bool gst)
{
    char plugin[VERSION_LEN];
    if (!part_version(0, out, VERSION_LEN)) return false;
    if (!gst) return true;
    if (!part_version(1, plugin, sizeof(plugin))) return false;
    size_t n = strlen(out);
    ksnprintf(out + n, VERSION_LEN - n, "+%s", plugin);
    return true;
}

/* Is the plugin part wanted: a list for it, and the engine that would load it */
static bool wants_plugin(void)
{
    struct vstat st;
    return &codecs_gst_list[0] < &codecs_gst_list_end[0] && !vfs_stat(ENGINE_INFO, &st);
}

struct entry { char name[NAME_LEN], sha[65]; uint64_t size; };

/* Where the files of one list, or of both, are read: start with { .parts = PARTS(gst) } */
struct cursor { int part, parts; const char *line; };

/* "file <name> <size> <sha256> ...": a name is one part of a path, never a way out of the folder */
static bool next_file(struct cursor *c, struct entry *e)
{
    const char *at;
    char size[21];
    for (; c->part < c->parts; c->part++, c->line = NULL) {
        const char *end = lists[c->part].end;
        if (!c->line) c->line = lists[c->part].start;
        if (!next_line(&c->line, end, "file", &at)) continue;
        return word(&at, end, e->name, sizeof(e->name)) && word(&at, end, size, sizeof(size)) &&
               word(&at, end, e->sha, sizeof(e->sha)) && e->name[0] != '.' && !strchr(e->name, '/') &&
               (e->size = number(size)) > 0;
    }
    return false;
}

/* Bytes of one list's packages: what there is to download */
static uint64_t download_of(int part)
{
    const char *line = lists[part].start, *end = lists[part].end, *at;
    uint64_t sum = 0;
    char size[21];
    while (next_line(&line, end, "package", &at))
        if (word(&at, end, NULL, 0) && word(&at, end, NULL, 0) && word(&at, end, size, sizeof(size)))
            sum += number(size);
    return sum;
}

/* ---- the folders ---- */

/* Delete one of our folders: <dir>/lib/<files>, <dir>/version. Nothing to do if it is not there. */
static int remove_folder(const char *dir)
{
    char path[VPATH_MAX];
    struct vdirent *de = kmalloc(sizeof(*de));
    struct vstat st;
    if (!de) return PKG_E_NOMEM;
    for (;;) {                                  /* one at a time: the folder changes meanwhile */
        ksnprintf(path, sizeof(path), "%s/lib", dir);
        int d = vfs_opendir(path), got;
        if (d < 0) break;
        while ((got = vfs_readdir(d, de)) == 1 && (!strcmp(de->name, ".") || !strcmp(de->name, ".."))) { }
        vfs_close(d);
        if (got != 1) break;
        ksnprintf(path, sizeof(path), "%s/lib/%s", dir, de->name);
        if (vfs_remove(path)) break;
    }
    kfree(de);
    ksnprintf(path, sizeof(path), "%s/version", dir);
    vfs_remove(path);
    ksnprintf(path, sizeof(path), "%s/lib", dir);
    vfs_remove(path);
    vfs_remove(dir);
    return vfs_stat(dir, &st) ? PKG_OK : PKG_E_IO;
}

/* Copy <from>/<e->name> to <STAGING_DIR>/lib/<e->name> if it is the file the list names. A file that <from> does
 * not have is taken from the installed folder, so that adding the plugin does not download the rest again. The
 * source is opened with the caller's own rights, the copy is written as root. */
static int take_file(const char *from, const struct entry *e, uint8_t *buf)
{
    char src[VPATH_MAX], dst[VPATH_MAX];
    if (strlen(from) + strlen(e->name) + 2 > sizeof(src)) return PKG_E_PATHLEN;
    ksnprintf(src, sizeof(src), "%s/%s", from, e->name);
    ksnprintf(dst, sizeof(dst), "%s/lib/%s", STAGING_DIR, e->name);
    struct vstat st;
    if (vfs_stat(src, &st)) ksnprintf(src, sizeof(src), "%s/lib/%s", ROOT_DIR, e->name);
    if (vfs_stat(src, &st) || st.type != VT_FILE) return PKG_E_NOTFOUND;
    if (st.size != e->size) return PKG_E_HASH;
    int in = vfs_open(src, VO_READ);
    if (in < 0) return PKG_E_IO;
    uint16_t was = current_task->uid;
    current_task->uid = 0;
    int out = vfs_open(dst, VO_WRITE | VO_CREAT | VO_TRUNC), r = out < 0 ? PKG_E_IO : PKG_OK;
    struct sha256 sha;
    sha256_init(&sha);
    uint64_t left = e->size;
    while (!r && left) {
        int n = vfs_read(in, buf, left < COPY_BUF ? (uint32_t)left : COPY_BUF);
        if (n <= 0) { r = PKG_E_IO; break; }
        sha256_update(&sha, buf, (size_t)n);
        int w = vfs_write(out, buf, (uint32_t)n);
        if (w != n) r = w == VE_NOSPC ? PKG_E_SPACE : PKG_E_IO;
        left -= (uint64_t)n;
    }
    if (!r) {
        uint8_t digest[32];
        char hex[65];
        sha256_final(&sha, digest);
        for (int i = 0; i < 32; i++) ksnprintf(hex + 2 * i, 3, "%02x", digest[i]);
        if (strcmp(hex, e->sha)) r = PKG_E_HASH;
    }
    if (out >= 0 && vfs_close(out) < 0 && !r) r = PKG_E_IO;
    if (!r && vfs_chmod(dst, 0755)) r = PKG_E_IO;
    vfs_close(in);
    current_task->uid = was;
    return r;
}

/* As root: an empty staging folder, and room on the disk for every file of the list */
static int prepare(bool gst)
{
    uint32_t bs = 0;
    uint64_t blocks = 0, used = 0, need = 0;
    struct cursor c = { .parts = PARTS(gst) };
    struct entry e;
    vfs_mkdir("/data");
    vfs_mkdir(PKG_CODECS_DIR);
    int r = remove_folder(STAGING_DIR);
    if (r) return r;
    vfs_sync();
    if (vfs_statfs(&bs, &blocks, &used) || !bs) return PKG_E_IO;
    while (next_file(&c, &e)) need += e.size / bs + e.size / bs / 64 + 8;
    if (blocks - used < need + 256) return PKG_E_SPACE;
    return vfs_mkdir_mode(STAGING_DIR, 0755) || vfs_mkdir_mode(STAGING_DIR "/lib", 0755) ? PKG_E_IO : PKG_OK;
}

/* As root: the version, then the new folder takes the name */
static int finish(const char *version)
{
    int fd = vfs_open(STAGING_DIR "/version", VO_WRITE | VO_CREAT | VO_TRUNC);
    if (fd < 0) return PKG_E_IO;
    char text[VERSION_LEN + 2];
    int n = ksnprintf(text, sizeof(text), "%s\n", version);
    int r = vfs_write(fd, text, (uint32_t)n) == n ? PKG_OK : PKG_E_IO;
    if (vfs_close(fd) < 0 && !r) r = PKG_E_IO;
    if (!r && vfs_sync()) r = PKG_E_IO;                     /* everything is on the disk before it has the name */
    if (!r) r = remove_folder(OLD_DIR);
    if (r) return r;
    struct vstat st;
    bool had = !vfs_stat(ROOT_DIR, &st);
    if (had && vfs_rename(ROOT_DIR, OLD_DIR)) return PKG_E_IO;
    if (vfs_rename(STAGING_DIR, ROOT_DIR)) {
        if (had) vfs_rename(OLD_DIR, ROOT_DIR);
        return PKG_E_IO;
    }
    if (vfs_sync()) return PKG_E_IO;
    remove_folder(OLD_DIR);                                 /* left to the next boot if it cannot go now */
    return PKG_OK;
}

/* A program needs an administrator's consent, root or not; the console and a service need root. */
static bool consented(const char *action)
{
    if (pkg_asked_by_program()) return session_admin_use(action, PKG_CODECS_CONSENT) == 1;
    return current_task->uid == 0;
}

/* ---- the calls ---- */

int pkg_codecs_state(struct pkg_codecs *out)
{
    memset(out, 0, sizeof(*out));
    struct entry e;
    char base[VERSION_LEN], with[VERSION_LEN];
    bool gst = wants_plugin();
    if (!list_version(base, false)) return PKG_OK;          /* none for this kind of computer */
    int fd = vfs_open(ROOT_DIR "/version", VO_READ);
    if (fd >= 0) {
        int n = vfs_read(fd, out->installed, sizeof(out->installed) - 1);
        vfs_close(fd);
        if (n > 0) out->installed[strcspn(out->installed, "\n")] = 0;
    }
    bool has_base = !strcmp(out->installed, base);
    bool has_both = list_version(with, true) && !strcmp(out->installed, with);
    if (has_both) gst = true;                   /* stays up to date where the engine is gone */
    if (!list_version(out->listed, gst)) return PKG_OK;
    struct cursor c = { .parts = PARTS(gst) };
    while (next_file(&c, &e)) out->bytes += e.size;
    /* where only the plugin is missing, only its packages are fetched */
    if (!(gst && (has_base || has_both))) out->download = download_of(0);
    if (gst) out->download += download_of(1);
    return PKG_OK;
}

int pkg_codecs_begin(void)
{
    char version[VERSION_LEN];
    if (!list_version(version, false)) return PKG_E_ARCH;
    if (!consented("codecs-install")) return PKG_E_PERM;
    rmutex_lock(&codecs_lock);
    approved.task = current_task->id;
    approved.serial = current_task->serial;
    approved.until = ticks + APPROVAL_MS;   /* a tick is a millisecond */
    approved.set = true;
    rmutex_unlock(&codecs_lock);
    return PKG_OK;
}

int pkg_codecs_commit(const char *folder)
{
    char version[VERSION_LEN];
    bool gst = wants_plugin();
    if (!list_version(version, gst)) return PKG_E_ARCH;
    uint8_t *buf = kmalloc(COPY_BUF);
    if (!buf) return PKG_E_NOMEM;
    rmutex_lock(&codecs_lock);
    bool mine = approved.set && approved.task == current_task->id && approved.serial == current_task->serial &&
                (int32_t)(approved.until - ticks) > 0;
    /* the console needs no earlier call */
    int r = mine || (!pkg_asked_by_program() && !current_task->uid) ? PKG_OK : PKG_E_PERM;
    uint16_t was = current_task->uid;
    if (!r) {
        current_task->uid = 0;
        r = prepare(gst);
        current_task->uid = was;
    }
    struct cursor c = { .parts = PARTS(gst) };
    struct entry e;
    while (!r && next_file(&c, &e)) r = take_file(folder, &e, buf);
    if (r != PKG_E_PERM) {
        current_task->uid = 0;
        if (!r) r = finish(version);
        if (r) remove_folder(STAGING_DIR);
        current_task->uid = was;
    }
    if (!r && mine) approved.set = false;                   /* used up; a failed try may be repeated */
    rmutex_unlock(&codecs_lock);
    kfree(buf);
    if (!r) kprintf("[pkg] media codecs %s installed\n", version);
    return r;
}

int pkg_codecs_remove(void)
{
    struct vstat st;
    if (vfs_stat(ROOT_DIR, &st)) return PKG_E_NOTFOUND;
    if (!consented("codecs-remove")) return PKG_E_PERM;
    rmutex_lock(&codecs_lock);
    uint16_t was = current_task->uid;
    current_task->uid = 0;
    int r = remove_folder(TRASH_DIR);
    if (!r && vfs_rename(ROOT_DIR, TRASH_DIR)) r = PKG_E_IO;    /* gone in one step */
    if (!r) {
        remove_folder(TRASH_DIR);
        if (vfs_sync()) r = PKG_E_IO;
    }
    current_task->uid = was;
    rmutex_unlock(&codecs_lock);
    return r;
}

/* Called once at boot, before programs run (pkg_boot) */
void pkg_codecs_boot(void)
{
    struct vstat st;
    if (vfs_stat(PKG_CODECS_DIR, &st)) return;
    if (vfs_stat(ROOT_DIR, &st) && !vfs_stat(OLD_DIR, &st)) vfs_rename(OLD_DIR, ROOT_DIR);
    remove_folder(STAGING_DIR);
    remove_folder(OLD_DIR);
    remove_folder(TRASH_DIR);
}
