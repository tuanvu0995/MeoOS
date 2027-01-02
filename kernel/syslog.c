/* Persistent kernel log: appends new lines of the kernel log ring to /var/log/messages.
 * Flash is the scarce resource, so writes are batched (see docs/system/reliability.md for the arithmetic):
 *   - the daemon (apps/syslogd.c) calls syslog_flush() when SYSLOG_BATCH_BYTES have piled up, or
 *     SYSLOG_FLUSH_MS after the first unwritten line; "reboot" and task faults flush too
 *   - /var/log/messages is rotated to messages.0 at SYSLOG_MAX_FILE bytes (one old file is kept)
 *   - a log storm cannot wear out the flash or fill the disk: at most SYSLOG_RATE_BYTES are written
 *     per SYSLOG_RATE_WINDOW_MS (the rest is dropped and counted), and nothing is written when
 *     fewer than SYSLOG_MIN_FREE_BLOCKS filesystem blocks are free. */
#include "kernel.h"
#include "ksync.h"
#include "vfs.h"
#include "reliab.h"

#ifndef SYSLOG_MAX_FILE
#define SYSLOG_MAX_FILE 65536u
#endif
#ifndef SYSLOG_RATE_BYTES
#define SYSLOG_RATE_BYTES 8192u
#endif
#ifndef SYSLOG_RATE_WINDOW_MS
#define SYSLOG_RATE_WINDOW_MS 60000u
#endif
#ifndef SYSLOG_BOOT_BYTES
#define SYSLOG_BOOT_BYTES 65536u        /* what the lines of the first window of uptime may take, beside the guard */
#endif
#ifndef SYSLOG_MIN_FREE_BLOCKS
#define SYSLOG_MIN_FREE_BLOCKS 32u      /* 128 KB with 4 KB blocks */
#endif
#define LOG_DIR   "/var/log"
#define LOG_FILE  "/var/log/messages"
#define LOG_OLD   "/var/log/messages.0"
#define OUT_SIZE  2048
#define LINE_MAX_LEN 240

static struct rmutex lock = RMUTEX_INIT;
static bool lock_ready;
static struct klog_cursor cursor;
static volatile bool flush_wanted;
static uint32_t file_size;              /* size of LOG_FILE as far as we know */
static bool size_known;
static uint32_t win_start, win_bytes, win_dropped;
static uint32_t boot_bytes;
/* statistics for /proc/syslog */
static uint32_t st_flushes, st_bytes, st_rotations, st_dropped, st_lost, st_errors;

void syslog_request_flush(void) { flush_wanted = true; }
bool syslog_flush_requested(void) { return flush_wanted; }
uint32_t syslog_pending(void)
{
    uint32_t n = klog_unread(&cursor);
    /* a finished storm still owes its "lines dropped" note: report one byte so that the daemon flushes */
    if (!n && win_dropped && ticks - win_start >= SYSLOG_RATE_WINDOW_MS) n = 1;
    return n;
}

/* SWITCH POINT for the wall clock: every line of the file starts with the text produced here.
 * 'ms' is the uptime at which the kernel printed the line. When include/clock.h's time_now() is
 * available, format a date here instead (and keep the uptime too, it is what makes boots tell apart). */
static int line_prefix(char *out, int max, uint32_t ms)
{
    return ksnprintf(out, max, "[%6u.%03u] ", (unsigned)(ms / 1000), (unsigned)(ms % 1000));
}

bool syslog_fs_has_room(void)       /* also the floor of the service logs (kernel/svc_log.c) */
{
    uint32_t bs;
    uint64_t blocks, used;
    if (vfs_statfs(&bs, &blocks, &used) < 0) return false;
    return blocks - used >= SYSLOG_MIN_FREE_BLOCKS;
}

static void ensure_dirs(void)
{
    struct vstat st;
    if (vfs_stat("/var", &st) < 0) vfs_mkdir("/var");
    if (vfs_stat(LOG_DIR, &st) < 0) vfs_mkdir(LOG_DIR);
}

/* Append 'n' bytes, rotating first if the file would grow past the limit. */
static void write_out(const char *buf, uint32_t n)
{
    if (!n) return;
    if (!syslog_fs_has_room()) { st_dropped++; st_errors++; return; }
    if (!size_known) {
        struct vstat st;
        file_size = vfs_stat(LOG_FILE, &st) == 0 ? st.size : 0;
        size_known = true;
    }
    if (file_size && file_size + n > SYSLOG_MAX_FILE) {
        vfs_remove(LOG_OLD);
        if (vfs_rename(LOG_FILE, LOG_OLD) < 0) vfs_remove(LOG_FILE);
        file_size = 0;
        st_rotations++;
    }
    bool fresh = file_size == 0;
    int fd = vfs_open(LOG_FILE, VO_WRITE | VO_CREAT | VO_APPEND);
    if (fd < 0) { st_errors++; return; }
    int w = vfs_write(fd, buf, n);
    vfs_close(fd);
    if (w < 0) { st_errors++; size_known = false; return; }
    if (fresh) vfs_chmod(LOG_FILE, 0640);   /* kernel messages are for root */
    file_size += (uint32_t)w;
    st_bytes += (uint32_t)w;
    st_flushes++;
}

/* Put one line into the output buffer (flushing it to flash when it is full), obeying the rate limit. A line
 * printed while the machine was starting ('ms', its uptime) has a budget of its own: a PC's boot alone is more
 * than one window allows, and happens once. */
static void emit(char *out, uint32_t *n, const char *line, uint32_t len, uint32_t ms)
{
    uint32_t now = ticks;
    if (now - win_start >= SYSLOG_RATE_WINDOW_MS) {
        win_start = now;
        win_bytes = 0;
    }
    if (ms < SYSLOG_RATE_WINDOW_MS && boot_bytes + len <= SYSLOG_BOOT_BYTES) boot_bytes += len;
    else if (win_bytes + len > SYSLOG_RATE_BYTES) { win_dropped++; st_dropped++; return; }
    else win_bytes += len;
    if (*n + len > OUT_SIZE) { write_out(out, *n); *n = 0; }
    memcpy(out + *n, line, len);
    *n += len;
}

void syslog_flush(void)
{
    if (!lock_ready) return;
    rmutex_lock(&lock);
    flush_wanted = false;
    char *out = kmalloc(OUT_SIZE + 64), *line = kmalloc(LINE_MAX_LEN + 48);
    if (out && line) {
        uint32_t n = 0, ms;
        int len;
        ensure_dirs();
        while ((len = klog_next_line(&cursor, line + 24, LINE_MAX_LEN, &ms)) >= 0) {
            if (!len) continue;
            int p = line_prefix(line, 24, ms);          /* the text goes right behind its prefix */
            memmove(line + p, line + 24, (size_t)len);
            line[p + len] = '\n';
            emit(out, &n, line, (uint32_t)(p + len + 1), ms);
        }
        if (cursor.lost) {
            int m = ksnprintf(line, 64, "[syslog] %u bytes of kernel log were overwritten before they were saved\n",
                              (unsigned)cursor.lost);
            st_lost += cursor.lost;
            cursor.lost = 0;
            emit(out, &n, line, (uint32_t)m, ticks);
        }
        if (win_dropped && ticks - win_start >= SYSLOG_RATE_WINDOW_MS) {
            /* tell the reader that the storm guard dropped lines (written even over the limit: one short line) */
            int m = ksnprintf(line, 96, "[syslog] log storm guard: %u lines dropped\n", (unsigned)win_dropped);
            win_dropped = 0;
            if (n + (uint32_t)m <= OUT_SIZE + 64) { memcpy(out + n, line, (size_t)m); n += (uint32_t)m; }
        }
        write_out(out, n);
    }
    kfree(out);
    kfree(line);
    rmutex_unlock(&lock);
}

void syslog_init(void)
{
    lock_ready = true;
}

int reliab_proc_syslog(char *b, int max)
{
    return ksnprintf(b, max, "file: %s\nsize: %u\nmax_file: %u\nflushes: %u\nbytes_written: %u\nrotations: %u\n"
                             "lines_dropped: %u\nlog_bytes_lost: %u\nerrors: %u\npending_bytes: %u\n",
                     LOG_FILE, (unsigned)file_size, (unsigned)SYSLOG_MAX_FILE, (unsigned)st_flushes, (unsigned)st_bytes,
                     (unsigned)st_rotations, (unsigned)st_dropped, (unsigned)st_lost, (unsigned)st_errors,
                     (unsigned)syslog_pending());
}
