/* The saved history (history.h). The file is plain text, one command line per line, mode 0600, owned by the
 * user it belongs to. A line is appended with one write; a file that has grown past HISTORY_LIMIT is rewritten
 * through a temporary file that replaces it. All sessions are tasks of one kernel, so one lock serialises
 * their reads and writes.
 *
 * Only a regular file that the user owns is read or written. The file system has no symbolic links; when it
 * gets them, the opens here must not follow one. */
#include "history.h"
#include "sh.h"                 /* LINE_MAX */
#include "vfs.h"
#include "pathbuf.h"
#include "ksync.h"
#include "utf8.h"
#include "monocypher.h"         /* crypto_wipe(): the lines that were read are not left in freed memory */

static struct rmutex lock = RMUTEX_INIT;

const char *history_get(const struct history *h, int i)
{
    const char *p = h->buf;
    while (i-- > 0) p += strlen(p) + 1;
    return p;
}

static void drop_oldest(struct history *h)
{
    int n = (int)strlen(h->buf) + 1;
    memmove(h->buf, h->buf + n, (size_t)(h->len - n));
    h->len -= n;
    h->count--;
}

/* Into memory; false if the line is not one to keep */
static bool keep(struct history *h, const char *line)
{
    int n = (int)strlen(line) + 1;
    if (n < 2 || n > LINE_MAX || line[0] == ' ' || line[0] == '\t') return false;
    if (h->count && !strcmp(history_get(h, h->count - 1), line)) return false;
    while (h->count && (h->count >= HISTORY_LINES || h->len + n > HISTORY_BYTES)) drop_oldest(h);
    memcpy(h->buf + h->len, line, (size_t)n);
    h->len += n;
    h->count++;
    return true;
}

/* What the line editor could have produced: UTF-8 without control characters (the file may have been edited) */
static bool typed_text(const char *s)
{
    for (int i = 0, n = (int)strlen(s); i < n; ) {
        uint32_t cp;
        int k = utf8_decode(s + i, n - i, &cp);
        if (k <= 0 || cp < 0x20 || (cp >= 0x7F && cp < 0xA0)) return false;
        i += k;
    }
    return true;
}

/* Open the file of this user. -1: there is none that may be used. Its size is stored in *size. */
static int open_own(const char *path, int flags, uint64_t *size)
{
    struct vstat st;
    if (!vfs_stat(path, &st) && st.type != VT_FILE) return -1;     /* a directory, a device: never opened */
    int fd = vfs_create(path, flags, 0600);
    if (fd < 0) return -1;
    if (vfs_fstat(fd, &st) || st.type != VT_FILE || st.uid != current_task->uid) { vfs_close(fd); return -1; }
    if (st.mode & 077) vfs_chmod(path, 0600);
    *size = st.size;
    return fd;
}

/* The end of the file, at most max bytes, from the start of a line on; NUL terminated. Returns the length. */
static int read_tail(int fd, uint64_t size, char *buf, int max)
{
    int skip = size > (uint64_t)max ? 1 : 0, got = 0, n;
    if (vfs_seek(fd, skip ? (int64_t)(size - (uint64_t)max) : 0, VS_SET) < 0) return 0;
    while (got < max && (n = vfs_read(fd, buf + got, (uint32_t)(max - got))) > 0) got += n;
    buf[got] = 0;
    if (skip) {                                         /* the first line is cut off: drop it */
        char *nl = strchr(buf, '\n');
        int drop = nl ? (int)(nl - buf) + 1 : got;
        memmove(buf, buf + drop, (size_t)(got - drop + 1));
        got -= drop;
    }
    return got;
}

static bool path_of(const char *home, const char *name, char *path)
{
    return ksnprintf(path, VPATH_MAX, "%s/%s", strcmp(home, "/") ? home : "", name) < VPATH_MAX;
}

void history_load(struct history *h, const char *home)
{
    PATH_BUF(path);
    if (!path) return;
    uint64_t size = 0;
    h->len = h->count = 0;
    if (!path_of(home, HISTORY_FILE, path)) return;
    char *text = kmalloc(HISTORY_BYTES + 1);
    if (!text) return;
    rmutex_lock(&lock);
    struct vstat st;
    int fd = vfs_stat(path, &st) ? -1 : open_own(path, VO_READ, &size);     /* no file is not made here */
    int n = fd >= 0 ? read_tail(fd, size, text, HISTORY_BYTES) : 0;
    if (fd >= 0) vfs_close(fd);
    rmutex_unlock(&lock);
    for (char *p = text; p < text + n; ) {
        char *nl = strchr(p, '\n');
        if (!nl) break;                                 /* a line that was not written to its end */
        *nl = 0;
        if (typed_text(p)) keep(h, p);
        p = nl + 1;
    }
    crypto_wipe(text, HISTORY_BYTES + 1);
    kfree(text);
}

/* Cut the file down to its newest lines. The caller holds the lock. Not inlined: its path buffer is only
 * needed when the file is cut. */
__attribute__((noinline)) static void trim(const char *path, const char *home)
{
    PATH_BUF(tmp);
    if (!tmp) return;
    uint64_t size = 0;
    if (!path_of(home, HISTORY_FILE ".tmp", tmp)) return;
    char *text = kmalloc(HISTORY_BYTES + 1);
    if (!text) return;
    int fd = open_own(path, VO_READ, &size);
    int n = fd >= 0 ? read_tail(fd, size, text, HISTORY_BYTES) : 0;
    if (fd >= 0) vfs_close(fd);
    if (n > 0) {
        vfs_remove(tmp);                                /* left over, or put there: VO_EXCL makes our own */
        int out = vfs_create(tmp, VO_WRITE | VO_CREAT | VO_EXCL, 0600);
        if (out >= 0) {
            bool ok = vfs_write(out, text, (uint32_t)n) == n && !vfs_fsync(out);
            ok = !vfs_close(out) && ok;
            if (!ok || vfs_rename(tmp, path)) vfs_remove(tmp);
        }
    }
    crypto_wipe(text, HISTORY_BYTES + 1);
    kfree(text);
}

void history_record(struct history *h, const char *line, const char *home)
{
    PATH_BUF(path);
    char *out = h->out;
    uint64_t size = 0;
    if (!keep(h, line) || !path || !path_of(home, HISTORY_FILE, path)) return;
    int n = ksnprintf(out, sizeof(h->out), "%s\n", line);
    rmutex_lock(&lock);
    int fd = open_own(path, VO_WRITE | VO_CREAT | VO_APPEND, &size);
    if (fd >= 0) {
        bool ok = vfs_write(fd, out, (uint32_t)n) == n;
        if (!ok) vfs_truncate(fd, size);                /* a full disk: no half line stays behind */
        vfs_close(fd);
        if (ok && size + (uint64_t)n > HISTORY_LIMIT) trim(path, home);
    }
    rmutex_unlock(&lock);
    crypto_wipe(out, sizeof(h->out));
}

void history_clear(struct history *h, const char *home)
{
    PATH_BUF(path);
    if (!path) return;
    crypto_wipe(h, sizeof(*h));
    if (!path_of(home, HISTORY_FILE, path)) return;
    rmutex_lock(&lock);
    struct vstat st;
    if (!vfs_stat(path, &st) && st.type == VT_FILE && st.uid == current_task->uid) vfs_remove(path);
    rmutex_unlock(&lock);
}
