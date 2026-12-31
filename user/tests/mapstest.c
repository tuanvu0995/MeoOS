/* TEST PROGRAM (make TESTS=1, tools/proc-test.py): /proc/self/maps.
 *
 *   mapstest      all checks, one line each, then "mapstest: all passed" */
#include "c3os.h"
#include "c3sys.h"
#include "c3os_syscall.h"

#define SC6(nr, a, b, c, d, e, f) c3_syscall(nr, (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), (long)(f))
enum { PROT_R = 1, PROT_W = 2, MAP_SHARED_ = 1, MAP_PRIVATE_ = 2, MAP_ANON_ = 0x20 };
#define AT_FDCWD_   (-100)
#define MAPPINGS    1500
#define TEXT_MAX    (400 * 1024)
#define MAPPED      "/tmp/mapstest.data"
#define ODD_NAME    "/tmp/mapstest\nodd"

static int failed;
static void check(const char *what, bool ok)
{
    printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
    failed += !ok;
}

static char *text;

/* The whole map, read in pieces of `piece` bytes. Its length, or -errno. */
static long read_map(const char *path, long piece)
{
    long fd = SC4(SYS_openat, AT_FDCWD_, path, 0, 0), n = 0, got = 0;
    if (fd < 0) return fd;
    while (n < TEXT_MAX - 1) {
        long want = TEXT_MAX - 1 - n < piece ? TEXT_MAX - 1 - n : piece;
        if ((got = SC3(SYS_read, fd, text + n, want)) <= 0) break;
        n += got;
    }
    SC1(SYS_close, fd);
    text[n] = 0;
    return got < 0 ? got : n;
}

static const char *hex(const char *s, uint64_t *v)
{
    for (*v = 0;; s++) {
        if (*s >= '0' && *s <= '9') *v = *v * 16 + (uint64_t)(*s - '0');
        else if (*s >= 'a' && *s <= 'f') *v = *v * 16 + (uint64_t)(*s - 'a' + 10);
        else return s;
    }
}

struct range { uint64_t start, end; const char *perms, *rest; };

/* The line that holds address at; *lines: how many there are, -1 if they are not in order */
static struct range find(uint64_t at, int *lines)
{
    struct range found = { 0, 0, "", "" };
    uint64_t last = 0;
    int n = 0;
    for (const char *s = text; *s; n++) {
        struct range r;
        const char *p = hex(s, &r.start);
        p = hex(p + 1, &r.end);
        r.perms = p + 1;
        r.rest = p + 6;
        if (r.start < last || r.end <= r.start) { n = -1; break; }
        last = r.end;
        if (at >= r.start && at < r.end) found = r;
        while (*s && *s != '\n') s++;
        if (*s) s++;
    }
    if (lines) *lines = n;
    return found;
}

static bool line_has(struct range r, const char *word)
{
    size_t n = strlen(word);
    for (const char *s = r.rest; *s && *s != '\n'; s++)
        if (!strncmp(s, word, n)) return true;
    return false;
}

int main(void)
{
    text = malloc(TEXT_MAX);
    if (!text) return 1;
    volatile int on_stack = 0;
    int lines = 0;
    long n = read_map("/proc/self/maps", 4096 * 4);
    struct range r = find((uint64_t)(uintptr_t)&on_stack, &lines);
    check("it can be read, its lines in order", n > 0 && lines > 0);
    check("the stack of the first thread is named, with its range",
          line_has(r, "[stack]") && !strncmp(r.perms, "rw-p", 4) && r.end - r.start == 0x100000);
    check("in pieces of 7 bytes it is the same", read_map("/proc/self/maps", 7) == n);
    long args = read_map("/proc/self/cmdline", 3);
    check("/proc/self/cmdline: the arguments, each with its zero byte", args == 9 && !memcmp(text, "mapstest", 9));
    n = read_map("/proc/self/maps", 4096 * 4);

    int f = vfs_open(MAPPED, VO_WRITE | VO_CREAT | VO_TRUNC);
    if (f >= 0) { vfs_write(f, text, 8192); vfs_close(f); }
    long fd = SC4(SYS_openat, AT_FDCWD_, MAPPED, 0, 0);
    long file = SC6(SYS_mmap, 0, 4096, PROT_R, MAP_PRIVATE_, fd, 4096);
    long mem = SC2(279 /* memfd_create */, "maps", 0);
    SC2(SYS_ftruncate, mem, 4096);
    long shared = SC6(SYS_mmap, 0, 4096, PROT_R | PROT_W, MAP_SHARED_, mem, 0);
    read_map("/proc/self/maps", 4096);
    r = find((uint64_t)file, NULL);
    check("a mapped file has its offset and path",
          file > 0 && !strncmp(r.perms, "r--p 00001000 00:00 ", 20) && line_has(r, MAPPED));
    r = find((uint64_t)shared, NULL);
    check("shared memory says s", shared > 0 && !strncmp(r.perms, "rw-s", 4));

    f = vfs_open(ODD_NAME, VO_WRITE | VO_CREAT | VO_TRUNC);
    if (f >= 0) { vfs_write(f, text, 4096); vfs_close(f); }
    long odd_fd = SC4(SYS_openat, AT_FDCWD_, ODD_NAME, 0, 0);
    long odd = SC6(SYS_mmap, 0, 4096, PROT_R, MAP_PRIVATE_, odd_fd, 0);
    read_map("/proc/self/maps", 4096);
    r = find((uint64_t)odd, NULL);
    check("a newline in a name is escaped", odd > 0 && line_has(r, "mapstest\\012odd"));
    vfs_remove(ODD_NAME);

    long end = SC1(214 /* brk */, 0);
    SC1(214, end + 8192);
    *(volatile char *)end = 1;
    read_map("/proc/self/maps", 4096);
    r = find((uint64_t)end, NULL);
    check("the heap is named", line_has(r, "[heap]"));

    int before = 0;
    find(0, &before);
    static long at[MAPPINGS];
    bool made = true;
    for (int i = 0; i < MAPPINGS; i++) {
        at[i] = SC6(SYS_mmap, 0, 4096, i & 1 ? PROT_R : PROT_R | PROT_W, MAP_PRIVATE_ | MAP_ANON_, -1, 0);
        made &= at[i] > 0;
    }
    int after = 0;
    n = read_map("/proc/self/maps", 65536);
    r = find((uint64_t)at[MAPPINGS - 1], &after);
    check("1500 more ranges are all listed", made && n > 0 && after >= before + MAPPINGS - 1 && r.end);
    for (int i = 0; i < MAPPINGS; i++) SC2(SYS_munmap, at[i], 4096);

    char own[32];
    snprintf(own, sizeof(own), "/proc/%d/maps", (int)SC0(SYS_getpid));
    check("by its own pid too", read_map(own, 4096) > 0);
    check("not another process's", read_map("/proc/1/maps", 4096) < 0);
    check("not for writing", SC4(SYS_openat, AT_FDCWD_, "/proc/self/maps", 1, 0) < 0);
    vfs_remove(MAPPED);
    if (failed) printf("mapstest: %d failed\n", failed);
    else printf("mapstest: all passed\n");
    return failed != 0;
}
