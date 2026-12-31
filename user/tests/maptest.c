/* TEST PROGRAM (make TESTS=1, tools/proc-test.py): private mappings of files and long reads and writes, at the level
 * of the system calls.
 *
 *   maptest        all checks, one line each, then "maptest: all passed"
 *   maptest hog    touches a mapped sparse file larger than the memory: the kernel must end it
 *
 * Its files are in /tmp, so it needs a disk driver that can map them (SenFS). */
#include "c3os.h"
#include "testarch.h"   /* user/tests/arch/<arch>/ */
#include "c3sys.h"
#include "c3os_syscall.h"
#include "c3thread.h"

#define PAGE   4096
#define BIG    (200 * 1024 + 100)           /* several read clusters and a short last page */
#define AT_CWD (-100)
#define RW     3                            /* PROT_READ | PROT_WRITE */
#define RX     5
#define R      1
#define SHARED  1
#define PRIVATE 2
#define ANON    0x20
#define RDONLY  0
#define WRONLY  1
#define RDWR    2
#define CREAT_TRUNC (0100 | 01000)

static int failed;
static void check(const char *what, bool ok)
{
    printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
    failed += !ok;
}

static long open_at(const char *path, int flags) { return SC4(SYS_openat, AT_CWD, path, flags, 0644); }
static long map(long len, int prot, int flags, long fd, long off) { return c3_syscall(SYS_mmap, 0, len, prot, flags, fd, off); }
static long unmap(long at, long len) { return SC2(SYS_munmap, at, len); }
static long protect(long at, long len, int prot) { return SC3(SYS_mprotect, at, len, prot); }
static bool is_error(long r) { return r < 0 && r > -4096; }

static unsigned char byte_at(long i) { return (unsigned char)(i * 7 + i / PAGE + 1); }

/* The bytes [from, to) of a mapping that starts at byte `off` of the pattern file */
static bool holds(const unsigned char *m, long off, long from, long to)
{
    for (long i = from; i < to; i++) if (m[i] != byte_at(off + i)) return false;
    return true;
}

static bool all_zero(const unsigned char *m, long from, long to)
{
    for (long i = from; i < to; i++) if (m[i]) return false;
    return true;
}

static bool make_file(const char *path, long len)
{
    static unsigned char block[PAGE];
    long fd = open_at(path, WRONLY | CREAT_TRUNC);
    if (fd < 0) return false;
    for (long done = 0; done < len; ) {
        long n = len - done < PAGE ? len - done : PAGE;
        for (long i = 0; i < n; i++) block[i] = byte_at(done + i);
        if (SC3(SYS_write, fd, block, n) != n) return false;
        done += n;
    }
    return SC1(SYS_close, fd) == 0;
}

/* One byte of the file, read through a descriptor of its own */
static int file_byte(const char *path, long at)
{
    unsigned char c = 0;
    long fd = open_at(path, RDONLY);
    if (fd < 0) return -1;
    SC3(SYS_lseek, fd, at, 0);
    long n = SC3(SYS_read, fd, &c, 1);
    SC1(SYS_close, fd);
    return n == 1 ? c : -1;
}

static void contents(void)
{
    const char *path = "/tmp/maptest";
    check("a file is made", make_file(path, BIG));
    long whole = (BIG + PAGE - 1) / PAGE * PAGE;
    long fd = open_at(path, RDONLY);
    long a = map(whole, RW, PRIVATE, fd, 0), b = map(whole, R, PRIVATE, fd, 0), c = map(PAGE, R, PRIVATE, fd, 3 * PAGE);
    check("mapped three times", fd >= 0 && !is_error(a) && !is_error(b) && !is_error(c));
    check("the descriptor can be closed", SC1(SYS_close, fd) == 0);
    unsigned char *m = (unsigned char *)a, *n = (unsigned char *)b, *third = (unsigned char *)c;
    check("the mapping holds the file, zeros after its end", holds(m, 0, 0, BIG) && all_zero(m, BIG, whole));
    check("an offset", holds(third, 3 * PAGE, 0, PAGE));

    /* gone through from start to end, a file is read in growing runs: every byte has to be where it belongs */
    enum { LONG = 1024 * 1024 + 300 };
    const char *far = "/tmp/maptest-long";
    bool made = make_file(far, LONG);
    long lf = open_at(far, RDONLY), whole_long = (LONG + PAGE - 1) / PAGE * PAGE;
    long la = map(whole_long, R, PRIVATE, lf, 0);
    check("a long file read through from the start", made && !is_error(la) && holds((unsigned char *)la, 0, 0, LONG) &&
          all_zero((unsigned char *)la, LONG, whole_long));
    unmap(la, whole_long);
    SC1(SYS_close, lf);
    SC3(SYS_unlinkat, AT_CWD, far, 0);

    m[0] ^= 0xff;                           /* a page that was read before */
    m[5 * PAGE] = 0;
    check("a write stays in its mapping", m[0] == (unsigned char)(byte_at(0) ^ 0xff) && holds(n, 0, 0, 8 * PAGE));
    check("and out of the file", file_byte(path, 0) == byte_at(0) && file_byte(path, 5 * PAGE) == byte_at(5 * PAGE));
    check("the rest of the copied page is the file's", holds(m, 0, 1, PAGE));

    fd = open_at(path, RDONLY);
    long d = map(4 * PAGE, RW, PRIVATE, fd, 0);
    unsigned char *k = (unsigned char *)d;
    SC3(SYS_lseek, fd, 8 * PAGE, 0);
    /* the kernel writes into a page it has to copy first: one that is mapped already, and one that is not */
    bool ok = k[PAGE] == byte_at(PAGE) && SC3(SYS_read, fd, k + PAGE, 2 * PAGE) == 2 * PAGE;
    check("read() into a mapping", ok && k[PAGE] == byte_at(8 * PAGE) && k[2 * PAGE] == byte_at(9 * PAGE));
    check("changes neither the file nor another mapping", holds(n, 0, PAGE, 3 * PAGE) && file_byte(path, PAGE) == byte_at(PAGE));
    SC1(SYS_close, fd);

    check("a read-only mapping made writable", protect(b, 2 * PAGE, RW) == 0);
    n[1] = 42;
    check("gets copies of its own", n[1] == 42 && file_byte(path, 1) == byte_at(1) && third[1] == byte_at(3 * PAGE + 1));
    check("writable, read-only, writable again", protect(b, 2 * PAGE, R) == 0 && n[1] == 42 && protect(b, 2 * PAGE, RW) == 0);
    n[2] = 43;
    check("keeps its copy", n[1] == 42 && n[2] == 43 && holds(n, 0, 3, PAGE));

    fd = open_at(path, RDWR);
    SC3(SYS_lseek, fd, 2 * PAGE, 0);
    unsigned char patch[4] = { 9, 9, 9, 9 };
    bool wrote = SC3(SYS_write, fd, patch, 4) == 4;
    long e = map(4 * PAGE, R, PRIVATE, fd, 0);
    unsigned char *after = (unsigned char *)e;
    check("a new mapping sees what write() changed", wrote && !is_error(e) && after[2 * PAGE] == 9 && holds(after, 0, 0, 2 * PAGE));
    check("ftruncate() shortens", SC2(SYS_ftruncate, fd, PAGE + 10) == 0);
    long f = map(2 * PAGE, R, PRIVATE, fd, 0);
    unsigned char *cut = (unsigned char *)f;
    check("and a new mapping ends there", !is_error(f) && holds(cut, 0, 0, PAGE + 10) && all_zero(cut, PAGE + 10, 2 * PAGE));
    SC1(SYS_close, fd);
    check("unmapped", !unmap(a, whole) && !unmap(b, whole) && !unmap(c, PAGE) && !unmap(d, 4 * PAGE) &&
                      !unmap(e, 4 * PAGE) && !unmap(f, 2 * PAGE));
    SC3(SYS_unlinkat, AT_CWD, path, 0);
}

/* Pages that were not touched yet come from the file also after it lost its name */
/* fallocate(): the file grows with zeros, never shrinks, and what was in it stays */
static void allocated(void)
{
    const char *path = "/tmp/maptest-alloc";
    bool made = make_file(path, 100);
    long fd = open_at(path, RDWR);
    check("fallocate() grows a file with zeros", made && SC4(SYS_fallocate, fd, 0, PAGE, 100) == 0 &&
          file_byte(path, PAGE + 99) == 0 && file_byte(path, PAGE + 100) == -1 && file_byte(path, 99) == byte_at(99));
    check("and neither shrinks it nor changes what it holds", SC4(SYS_fallocate, fd, 0, 0, 10) == 0 &&
          file_byte(path, PAGE + 99) == 0 && file_byte(path, 10) == byte_at(10));
    check("a length of 0 or a negative offset is refused", SC4(SYS_fallocate, fd, 0, 0, 0) == -C3_EINVAL &&
          SC4(SYS_fallocate, fd, 0, -1, 10) == -C3_EINVAL);
    check("so is another mode", SC4(SYS_fallocate, fd, 1, 0, 10) == -C3_EOPNOTSUPP);
    SC1(SYS_close, fd);
    fd = open_at(path, RDONLY);
    check("and a descriptor that cannot write", SC4(SYS_fallocate, fd, 0, 0, 2 * PAGE) == -C3_EBADF);
    SC1(SYS_close, fd);
    SC3(SYS_unlinkat, AT_CWD, path, 0);
}

/* "Cached:" of /proc/meminfo, in kB; -1: not there */
static long cached_kb(void)
{
    static char b[1024];
    long fd = open_at("/proc/meminfo", RDONLY);
    long n = fd < 0 ? -1 : SC3(SYS_read, fd, b, sizeof(b) - 1);
    if (fd >= 0) SC1(SYS_close, fd);
    for (long i = 0; i + 7 < n; i++) {
        if ((i && b[i - 1] != '\n') || __builtin_memcmp(b + i, "Cached:", 7)) continue;
        long v = 0;
        for (i += 7; i < n && b[i] == ' '; i++) { }
        for (; i < n && b[i] >= '0' && b[i] <= '9'; i++) v = v * 10 + b[i] - '0';
        return v;
    }
    return -1;
}

/* read() of [at, at + len) gives the pattern from `from` */
static bool reads(long fd, long at, long len, long from)
{
    static unsigned char b[3 * PAGE];
    if (SC3(SYS_lseek, fd, at, 0) != at || SC3(SYS_read, fd, b, len) != len) return false;
    return holds(b, from, 0, len);
}

/* read() is served from the page cache: it has to follow everything that changes the file */
static void cached(void)
{
    const char *path = "/tmp/maptest-read", *other = "/tmp/maptest-read2";
    bool made = make_file(path, BIG);
    long fd = open_at(path, RDWR);
    check("read in one piece and out of the middle", made && reads(fd, 0, 3 * PAGE, 0) && reads(fd, 7 * PAGE - 5, 10, 7 * PAGE - 5) &&
          reads(fd, BIG - 50, 50, BIG - 50));
    bool all = true;
    for (long at = 0; all && at + PAGE <= BIG; at += PAGE) all = reads(fd, at, PAGE, at);
    check("and from start to end", all && cached_kb() >= BIG / 1024);
    unsigned char b[8] = { 9, 9, 9, 9 };
    bool wrote = SC3(SYS_lseek, fd, 2 * PAGE, 0) == 2 * PAGE && SC3(SYS_write, fd, b, 4) == 4;
    check("after write()", wrote && file_byte(path, 2 * PAGE) == 9 && file_byte(path, 2 * PAGE + 4) == byte_at(2 * PAGE + 4));
    long a = map(PAGE, RW, SHARED, fd, PAGE);
    if (!is_error(a)) ((unsigned char *)a)[3] = 77;
    check("sees a store through a shared mapping", !is_error(a) && file_byte(path, PAGE + 3) == 77);
    unmap(a, PAGE);
    check("ftruncate() ends it", SC2(SYS_ftruncate, fd, PAGE) == 0 && file_byte(path, PAGE) == -1 && file_byte(path, 10) == byte_at(10));
    check("and growing again reads zeros", SC2(SYS_ftruncate, fd, 2 * PAGE) == 0 && file_byte(path, PAGE + 3) == 0);
    SC1(SYS_close, fd);
    bool second = make_file(other, 100) && file_byte(other, 0) == byte_at(0);
    check("a file renamed over it is read, not the old one",
          second && SC4(SYS_renameat, AT_CWD, other, AT_CWD, path) == 0 && file_byte(path, 99) == byte_at(99) && file_byte(path, 100) == -1);
    SC3(SYS_unlinkat, AT_CWD, path, 0);
}

static void removed(void)
{
    const char *path = "/tmp/maptest5";
    make_file(path, BIG);
    long whole = (BIG + PAGE - 1) / PAGE * PAGE;
    long fd = open_at(path, RDONLY), a = map(whole, R, PRIVATE, fd, 0);
    SC1(SYS_close, fd);
    check("a mapped file is removed", !is_error(a) && SC3(SYS_unlinkat, AT_CWD, path, 0) == 0);
    check("another file takes the name", make_file(path, PAGE));
    check("the mapping goes on with the old one", holds((unsigned char *)a, 0, 0, BIG));
    unmap(a, whole);
    SC3(SYS_unlinkat, AT_CWD, path, 0);
}

/* A read-only shared mapping follows the file */
static void shared(void)
{
    const char *path = "/tmp/maptest7";
    make_file(path, PAGE + 100);
    long fd = open_at(path, RDWR), a = map(2 * PAGE, R, SHARED, fd, 0), b = map(2 * PAGE, RW, PRIVATE, fd, 0);
    unsigned char *m = (unsigned char *)a, *own = (unsigned char *)b;
    check("mapped shared", !is_error(a) && holds(m, 0, 0, PAGE + 100) && all_zero(m, PAGE + 100, 2 * PAGE));
    own[PAGE] = 5;                                      /* a copy of the second page */
    unsigned char patch[200];
    for (int i = 0; i < 200; i++) patch[i] = 9;
    SC3(SYS_lseek, fd, PAGE, 0);
    check("write() past the end of the file", SC3(SYS_write, fd, patch, 200) == 200);
    check("shows in the shared mapping", m[PAGE] == 9 && m[PAGE + 199] == 9 && m[PAGE + 200] == 0 && holds(m, 0, 0, PAGE));
    check("and not in a private copy", own[PAGE] == 5);
    long ro = open_at(path, RDONLY), c = map(PAGE, R, SHARED, ro, 0);
    check("one of a descriptor that only reads cannot be made writable", !is_error(c) && protect(c, PAGE, RW) == -13);
    unmap(c, PAGE);
    SC1(SYS_close, ro);
    SC2(SYS_ftruncate, fd, 10);
    check("ftruncate() leaves zeros behind the new end", holds(m, 0, 0, 10) && all_zero(m, 10, 2 * PAGE));
    SC3(SYS_lseek, fd, PAGE, 0);
    check("and what is written there later shows", SC3(SYS_write, fd, patch, 200) == 200 && m[PAGE] == 9 && all_zero(m, 10, PAGE));
    unmap(a, 2 * PAGE);
    unmap(b, 2 * PAGE);
    SC1(SYS_close, fd);
    SC3(SYS_unlinkat, AT_CWD, path, 0);
}

/* Blocks of the disk that are free, as of the last commit */
static long free_blocks(long fd)
{
    uint64_t info[15];
    SC0(SYS_sync);
    return SC2(44 /* fstatfs */, fd, info) ? -1 : (long)info[3];
}

/* A file that lost its name before it was mapped goes with its last mapping: its blocks come back */
static void removed_first(void)
{
    const char *path = "/tmp/maptest9";
    long dir = open_at("/tmp", RDONLY), before = free_blocks(dir);
    make_file(path, 4 * BIG);
    long fd = open_at(path, RDONLY);
    SC3(SYS_unlinkat, AT_CWD, path, 0);
    long a = map(PAGE, R, PRIVATE, fd, 0);
    check("a removed file is mapped", !is_error(a) && *(unsigned char *)a == byte_at(0));
    SC1(SYS_close, fd);
    unmap(a, PAGE);
    long after = 0;
    for (int i = 0; i < 80 && (after = free_blocks(dir)) < before - 16; i++) {
        long nap[2] = { 0, 100000000 };
        SC2(SYS_nanosleep, nap, 0);
    }
    check("its blocks come back once it is unmapped", before > 0 && after >= before - 16);
    SC1(SYS_close, dir);
}

/* A writable shared mapping is the file */
static void written(void)
{
    enum { MS_SYNC = 4 };
    const char *path = "/tmp/maptest8";
    make_file(path, 3 * PAGE + 100);
    long fd = open_at(path, RDWR), a = map(4 * PAGE, RW, SHARED, fd, 0), b = map(4 * PAGE, R, SHARED, fd, 0);
    unsigned char *m = (unsigned char *)a, *other = (unsigned char *)b;
    check("mapped shared and writable", !is_error(a) && holds(m, 0, 0, 3 * PAGE + 100));
    m[0] = 'x';
    check("a write shows in another mapping", other[0] == 'x');
    check("and in read()", file_byte(path, 0) == 'x');
    check("msync()", SC3(SYS_msync, a, 4 * PAGE, MS_SYNC) == 0);
    m[PAGE + 7] = 's';
    check("fsync() takes what the mapping wrote", SC1(SYS_fsync, fd) == 0);
    SC1(C3_test_object, 10);                            /* from here the pages show what the disk holds */
    check("and it is on the disk", m[PAGE + 7] == 's' && m[0] == 'x');
    m[1] = 'y';
    m[PAGE] = 'z';
    m[3 * PAGE + 200] = 'q';                            /* past the end: it stays in memory */
    check("written again after it", file_byte(path, 1) == 'y' && file_byte(path, PAGE) == 'z');
    check("mprotect() to read-only and back", protect(a, 4 * PAGE, R) == 0 && protect(a, 4 * PAGE, RW) == 0);
    m[2 * PAGE] = 'w';
    long t[2];
    bool through = SC3(SYS_pipe2, t, 0, 0) == 0;       /* the kernel writes into the mapping */
    int *ends = (int *)t;
    through = through && SC3(SYS_write, ends[1], "k", 1) == 1 && SC3(SYS_read, ends[0], m + 2 * PAGE + 1, 1) == 1;
    check("the kernel writes into it", through && m[2 * PAGE + 1] == 'k');
    SC1(SYS_close, ends[0]);
    SC1(SYS_close, ends[1]);
    check("unmapped", !unmap(a, 4 * PAGE) && !unmap(b, 4 * PAGE));
    /* no mapping is left: read() now comes from the disk alone */
    check("all of it is in the file", file_byte(path, 0) == 'x' && file_byte(path, 1) == 'y' && file_byte(path, PAGE) == 'z' &&
          file_byte(path, 2 * PAGE) == 'w' && file_byte(path, 2 * PAGE + 1) == 'k' && file_byte(path, 2) == byte_at(2));
    check("and it is no longer than before", SC3(SYS_lseek, fd, 0, 2) == 3 * PAGE + 100);
    SC1(SYS_close, fd);
    SC3(SYS_unlinkat, AT_CWD, path, 0);
}

/* What can go wrong around a write-back */
static void unhappy(void)
{
    enum { MS_SYNC = 4, FAIL_NEXT = 11, REREAD = 10 };
    const char *path = "/tmp/maptest11";
    make_file(path, 2 * PAGE + 100);
    long fd = open_at(path, RDWR), a = map(4 * PAGE, RW, SHARED, fd, 0), b = map(4 * PAGE, RW, SHARED, fd, 0);
    unsigned char *m = (unsigned char *)a, *n = (unsigned char *)b;

    m[5] = 'u';
    check("an ftruncate() that fails", is_error(SC2(SYS_ftruncate, fd, -1L)));       /* more than a file may hold */
    check("leaves what a mapping wrote", m[5] == 'u' && !SC3(SYS_msync, a, 4 * PAGE, MS_SYNC));
    SC1(C3_test_object, REREAD);                        /* the pages show what the disk holds */
    check("and it reaches the disk", m[5] == 'u');

    m[6] = 'e';
    n[PAGE] = 'f';
    SC1(C3_test_object, FAIL_NEXT);
    check("msync() gives the error of the disk", SC3(SYS_msync, a, 4 * PAGE, MS_SYNC) == -28);
    check("another mapping is told too", SC3(SYS_msync, b, 4 * PAGE, MS_SYNC) == -28);
    check("each once", !SC3(SYS_msync, a, 4 * PAGE, MS_SYNC) && !SC3(SYS_msync, b, 4 * PAGE, MS_SYNC));
    SC1(C3_test_object, REREAD);
    check("the pages stayed marked and were written the next time", m[6] == 'e' && m[PAGE] == 'f');

    m[2 * PAGE + 200] = 'g';                            /* behind the end of the file */
    check("the file grows", !SC2(SYS_ftruncate, fd, 3 * PAGE));
    check("zeros where only a mapping had written", m[2 * PAGE + 200] == 0);
    m[2 * PAGE + 300] = 'h';
    check("to the middle of a page", !SC2(SYS_ftruncate, fd, 3 * PAGE + 50));
    m[3 * PAGE + 200] = 'i';                            /* behind the end again */
    SC3(SYS_lseek, fd, 3 * PAGE + 1000, 0);
    check("a write() further behind the end", SC3(SYS_write, fd, "z", 1) == 1);
    check("shows zeros in the gap, and keeps what was in the file",
          m[3 * PAGE + 200] == 0 && m[3 * PAGE + 1000] == 'z' && m[2 * PAGE + 300] == 'h');

    m[7] = 's';
    SC0(SYS_sync);
    SC1(C3_test_object, REREAD);
    check("sync() writes what mappings wrote", m[7] == 's');
    m[9] = 'k';                                         /* mprotect() takes the mark of a page whose write-back fails */
    SC1(C3_test_object, FAIL_NEXT);
    check("mprotect() to read-only with a failing write-back", !protect(a, 4 * PAGE, R));
    check("msync() tells it and writes the page after all", SC3(SYS_msync, a, 4 * PAGE, MS_SYNC) == -28);
    SC1(C3_test_object, REREAD);
    check("which is on the disk", m[9] == 'k' && !protect(a, 4 * PAGE, RW));

    m[10] = 'v';
    SC3(SYS_lseek, fd, 0x7FFFFFFFFFFFF000L, 0);         /* the end of what a file may reach: a write fails there */
    check("a write() that fails", is_error(SC3(SYS_write, fd, "z", 1)));
    check("leaves what a mapping wrote too", m[10] == 'v' && !SC3(SYS_msync, a, 4 * PAGE, MS_SYNC));
    unmap(a, 4 * PAGE);
    unmap(b, 4 * PAGE);
    check("and the file holds it", file_byte(path, 10) == 'v');

    a = map(PAGE, R, SHARED, fd, 0);
    check("a writable descriptor's read-only mapping can be made writable", !is_error(a) && !protect(a, PAGE, RW));
    *(unsigned char *)a = 'p';
    unmap(a, PAGE);
    check("and writes the file", file_byte(path, 0) == 'p');
    SC1(SYS_close, fd);
    SC3(SYS_unlinkat, AT_CWD, path, 0);
}

/* Files whose write-back error nobody reads are kept, but no more than 64 of them */
#define UNREAD 70
static void unread_errors(void)
{
    enum { FAIL_NEXT = 11 };
    char path[] = "/tmp/mapfail00";
    for (int i = 0; i < UNREAD; i++) {
        path[12] = (char)('0' + i / 10);
        path[13] = (char)('0' + i % 10);
        make_file(path, PAGE);
        long fd = open_at(path, RDWR), a = map(PAGE, RW, SHARED, fd, 0);
        if (is_error(a)) break;
        *(unsigned char *)a = 'x';
        SC1(C3_test_object, FAIL_NEXT);
        unmap(a, PAGE);
        SC1(SYS_close, fd);
    }
    long fd = open_at(path, RDONLY), a = map(PAGE, R, SHARED, fd, 0);       /* the next open drops what is too many */
    check("the newest of 70 unread errors is still told", SC1(SYS_fsync, fd) == -28);
    unmap(a, PAGE);
    SC1(SYS_close, fd);
    fd = open_at("/tmp/mapfail00", RDONLY);
    check("the oldest is forgotten", SC1(SYS_fsync, fd) == 0);
    SC1(SYS_close, fd);
    for (int i = 0; i < UNREAD; i++) {
        path[12] = (char)('0' + i / 10);
        path[13] = (char)('0' + i % 10);
        SC3(SYS_unlinkat, AT_CWD, path, 0);
    }
}

/* "maptest dirty" writes a mapping and then msync()s it for ever, until it is killed; "maptest verify" says
 * whether all of it reached the file */
#define DIRTY_BYTES (8L << 20)
static int dirty(void)
{
    long fd = open_at("/tmp/mapkill", RDWR | CREAT_TRUNC);
    if (fd < 0 || SC2(SYS_ftruncate, fd, DIRTY_BYTES)) return 1;
    long a = map(DIRTY_BYTES, RW, SHARED, fd, 0);
    if (is_error(a)) return 1;
    for (long at = 0; at < DIRTY_BYTES; at += PAGE) *(volatile unsigned char *)(a + at) = byte_at(at);
    printf("maptest: written by %ld.\n", (long)SC0(172 /* getpid */));
    for (;;) SC3(SYS_msync, a, DIRTY_BYTES, 4);
}

/* "maptest other": another process asks for the same file while "dirty" runs */
static int also_fsync(void)
{
    long fd = open_at("/tmp/mapkill", RDONLY);
    int bad = fd < 0;
    for (int i = 0; i < 20 && !bad; i++) bad = SC1(SYS_fsync, fd) != 0;
    printf("maptest: fsync from a second process %s\n", bad ? "failed" : "answered");
    return bad;
}

static int verify(void)
{
    int bad = 0;
    for (long at = 0; at < DIRTY_BYTES; at += PAGE) bad += file_byte("/tmp/mapkill", at) != byte_at(at);
    printf("maptest: %d pages did not reach the file\n", bad);
    SC3(SYS_unlinkat, AT_CWD, "/tmp/mapkill", 0);
    return bad != 0;
}

/* For tools/map-write-test.py: what a mapping wrote and the machine was then switched off or lost its power.
 * "maptest keep" writes and stays without msync(), "maptest synced" calls msync(MS_SYNC) first, "maptest check"
 * says whether the file holds it, "maptest full" fills the disk under a mapping. */
#define KEPT_PATH  "/root/mapkept"
#define KEPT_BYTES (256L * PAGE)

static int keep(bool synced)
{
    long fd = open_at(KEPT_PATH, RDWR | CREAT_TRUNC);
    if (fd < 0 || SC2(SYS_ftruncate, fd, KEPT_BYTES)) return 1;
    long a = map(KEPT_BYTES, RW, SHARED, fd, 0);
    if (is_error(a)) return 1;
    if (synced && SC1(SYS_fsync, fd)) return 1;             /* the file itself and its name are on the disk */
    if (!synced) SC0(SYS_sync);
    for (long at = 0; at < KEPT_BYTES; at += PAGE) *(volatile unsigned char *)(a + at) = byte_at(at + 1);
    if (synced && SC3(SYS_msync, a, KEPT_BYTES, 4)) return 1;
    printf("maptest: %s by %ld.\n", synced ? "synced" : "kept", (long)SC0(172 /* getpid */));
    for (;;) {
        long t[2] = { 3600, 0 };
        SC2(SYS_nanosleep, t, 0);
    }
}

static int kept(void)
{
    int bad = 0;
    for (long at = 0; at < KEPT_BYTES; at += PAGE) bad += file_byte(KEPT_PATH, at) != byte_at(at + 1);
    printf("maptest: %d of %ld pages are not in the file\n", bad, KEPT_BYTES / PAGE);
    return bad != 0;
}

/* msync() on a disk with no block left: it says so, keeps the pages, and writes them once there is room */
static int full_disk(void)
{
    static unsigned char block[64 * 1024];
    long fd = open_at("/root/mapfull", RDWR | CREAT_TRUNC), filler = open_at("/root/filler", WRONLY | CREAT_TRUNC);
    if (fd < 0 || filler < 0 || SC2(SYS_ftruncate, fd, KEPT_BYTES)) return 1;
    long a = map(KEPT_BYTES, RW, SHARED, fd, 0);
    if (is_error(a)) return 1;
    for (long n = sizeof(block); n >= PAGE; n /= 2)
        while (SC3(SYS_write, filler, block, n) == n) { }
    SC0(SYS_sync);
    for (long at = 0; at < KEPT_BYTES; at += PAGE) *(volatile unsigned char *)(a + at) = byte_at(at + 1);
    long full = SC3(SYS_msync, a, KEPT_BYTES, 4);
    check("msync() on a full disk says so", full == -28);
    SC1(SYS_close, filler);
    SC3(SYS_unlinkat, AT_CWD, "/root/filler", 0);
    SC0(SYS_sync);
    check("with room again the pages are written", !SC3(SYS_msync, a, KEPT_BYTES, 4));
    unmap(a, KEPT_BYTES);
    int bad = 0;
    for (long at = 0; at < KEPT_BYTES; at += PAGE) bad += file_byte("/root/mapfull", at) != byte_at(at + 1);
    check("all of them are in the file", bad == 0);
    SC1(SYS_close, fd);
    SC3(SYS_unlinkat, AT_CWD, "/root/mapfull", 0);
    if (failed) printf("maptest: %d FAILED\n", failed);
    else printf("maptest: all passed\n");
    return failed != 0;
}

static void refusals(void)
{
    const char *path = "/tmp/maptest2";
    make_file(path, 2 * PAGE);
    long ro = open_at(path, RDONLY), wo = open_at(path, WRONLY);
    check("a writable shared mapping needs a descriptor that may write", map(PAGE, RW, SHARED, ro, 0) == -13);
    check("and may read", map(PAGE, RW, SHARED, wo, 0) == -13);
    long app = open_at(path, RDWR | 02000);
    check("one that appends is refused", map(PAGE, RW, SHARED, app, 0) == -13);
    SC1(SYS_close, app);
    long accounts = open_at("/etc/passwd", RDWR);
    check("the user database is not written through a mapping", accounts >= 0 && map(PAGE, RW, SHARED, accounts, 0) == -13);
    SC1(SYS_close, accounts);
    check("an offset inside a page", map(PAGE, R, PRIVATE, ro, 100) == -22);
    check("a descriptor that may not read", map(PAGE, R, PRIVATE, wo, 0) == -13);
    check("a folder", is_error(map(PAGE, R, PRIVATE, open_at("/tmp", RDONLY), 0)));
    check("no descriptor", map(PAGE, R, PRIVATE, 29, 0) == -9);
    check("writable and executable", map(PAGE, RW | RX, PRIVATE, ro, 0) == -13);
    SC1(SYS_close, ro);
    SC1(SYS_close, wo);
    SC3(SYS_unlinkat, AT_CWD, path, 0);
}

static void code(void)
{
    const char *path = "/tmp/maptest3";
    static const uint32_t answer[2] = { TEST_CODE0(42), TEST_CODE1 };
    long fd = open_at(path, RDWR | CREAT_TRUNC);
    check("code is written to a file", SC3(SYS_write, fd, answer, sizeof(answer)) == (long)sizeof(answer));
    long a = map(PAGE, RX, PRIVATE, fd, 0);
    check("mapped executable, it runs", !is_error(a) && ((int (*)(void))a)() == 42);
    static const uint32_t other = TEST_CODE0(7);
    SC3(SYS_lseek, fd, 0, 0);
    SC3(SYS_write, fd, &other, sizeof(other));
    long b = map(PAGE, RX, PRIVATE, fd, 0);
    check("rewritten, a new mapping runs the new code", !is_error(b) && ((int (*)(void))b)() == 7);
    check("a file mapped executable is not opened for writing", open_at(path, WRONLY) == -26);
    check("nor truncated", open_at(path, WRONLY | CREAT_TRUNC) == -26 && SC2(SYS_ftruncate, fd, 0) == -26);
    unmap(a, PAGE);
    unmap(b, PAGE);
    long again = open_at(path, WRONLY);
    check("once nothing runs it, it is", !is_error(again));
    SC1(SYS_close, again);
    SC1(SYS_close, fd);
    SC3(SYS_unlinkat, AT_CWD, path, 0);
}

/* The number getdents64 gives for `name` in `folder`, 0: not listed */
static uint64_t listed_number(const char *folder, const char *name)
{
    static unsigned char buf[2048];
    long dir = open_at(folder, RDONLY), n;
    uint64_t found = 0;
    while (!found && (n = SC3(SYS_getdents64, dir, buf, sizeof(buf))) > 0)
        for (long at = 0; at < n && !found; at += buf[at + 16] | buf[at + 17] << 8)
            if (!strcmp((char *)buf + at + 19, name)) memcpy(&found, buf + at, 8);
    SC1(SYS_close, dir);
    return found;
}

static uint64_t stat_number(const char *path)
{
    static uint64_t st[18];
    return SC4(SYS_newfstatat, AT_CWD, path, st, 0) ? 0 : st[1];
}

static void numbers(void)
{
    const char *path = "/tmp/maptest12";
    make_file(path, 10);
    uint64_t disk = stat_number(path), proc = stat_number("/proc/meminfo"), dev = stat_number("/dev/null");
    check("a listing gives a file the number stat() gives", disk && listed_number("/tmp", "maptest12") == disk);
    check("in /proc and /dev too", proc && dev && listed_number("/proc", "meminfo") == proc &&
          listed_number("/dev", "null") == dev);
    check("and no two of them are the same", proc != dev && proc != disk && dev != disk &&
          stat_number("/proc") != stat_number("/dev"));
    SC3(SYS_unlinkat, AT_CWD, path, 0);
}

/* madvise(): the pages go, the range stays */
static void discard(void)
{
    enum { DONTNEED = 4, FREE = 8 };
    const char *path = "/tmp/maptest6";
    make_file(path, 4 * PAGE);
    long fd = open_at(path, RDONLY), a = map(4 * PAGE, RW, PRIVATE, fd, 0);
    long z = map(4 * PAGE, RW, PRIVATE | ANON, -1, 0);
    unsigned char *m = (unsigned char *)a, *zero = (unsigned char *)z;
    m[0] = (unsigned char)~byte_at(0);
    zero[0] = 1;
    zero[PAGE] = 2;
    check("MADV_DONTNEED of anonymous memory", SC3(SYS_madvise, z, PAGE, DONTNEED) == 0 && zero[0] == 0 && zero[PAGE] == 2);
    check("MADV_FREE of anonymous memory", SC3(SYS_madvise, z + PAGE, PAGE, FREE) == 0 && zero[PAGE] == 0);
    check("MADV_DONTNEED of a file brings the file back", SC3(SYS_madvise, a, PAGE, DONTNEED) == 0 && holds(m, 0, 0, PAGE));
    check("hints, and what is not known", SC3(SYS_madvise, a, PAGE, 3) == 0 && SC3(SYS_madvise, a, PAGE, 99) == -22 &&
                                          SC3(SYS_madvise, a + 1, PAGE, DONTNEED) == -22);
    check("a hole in the range", !unmap(z + PAGE, PAGE) && SC3(SYS_madvise, z, 3 * PAGE, DONTNEED) == -12);
    unmap(z, 4 * PAGE);
    unmap(a, 4 * PAGE);
    SC1(SYS_close, fd);
    SC3(SYS_unlinkat, AT_CWD, path, 0);
}

static long now_us(void)
{
    long t[2];
    SC2(SYS_clock_gettime, 1, t);
    return t[0] * 1000000 + t[1] / 1000;
}

/* What a process may make executable: as this program (run from the system image), then as one of an installed
 * package without and with the right to generate code (a test call sets that) */
static void generated(void)
{
    enum { WX = 7, CODE_PACKAGE = 1, CODE_JIT = 2 };
    static const uint32_t answer[2] = { TEST_CODE0(42), TEST_CODE1 };
    const char *path = "/tmp/maptest10";
    long a = map(PAGE, RW, PRIVATE | ANON, -1, 0);
    check("anonymous memory is made executable by a program that is no package's", protect(a, PAGE, RX) == 0);
    check("but never writable and executable at once", protect(a, PAGE, WX) == -13 && map(PAGE, WX, PRIVATE | ANON, -1, 0) == -13);
    unmap(a, PAGE);

    make_file(path, PAGE);
    SC2(C3_test_object, 9, CODE_PACKAGE);
    a = map(PAGE, RW, PRIVATE | ANON, -1, 0);
    check("a package: no executable anonymous memory",
          map(PAGE, RX, PRIVATE | ANON, -1, 0) == -13 && protect(a, PAGE, RX) == -13);
    unmap(a, PAGE);
    long fd = open_at(path, RDONLY);
    check("root's own file outside the places of installed code does not run", map(PAGE, RX, PRIVATE, fd, 0) == -13);
    SC1(SYS_close, fd);
    SC3(34 /* mkdirat */, AT_CWD, "/data", 0755);
    SC3(34, AT_CWD, "/data/apps", 0755);
    SC3(34, AT_CWD, "/data/apps/maptest", 0755);
    SC3(34, AT_CWD, "/data/appsx", 0755);
    SC2(C3_test_object, 9, 0);
    make_file("/data/appsx/code", PAGE);
    make_file("/data/apps/maptest/code", PAGE);
    SC2(C3_test_object, 9, CODE_PACKAGE);
    fd = open_at("/data/appsx/code", RDONLY);
    check("nor in a folder whose name only starts the same", map(PAGE, RX, PRIVATE, fd, 0) == -13);
    SC1(SYS_close, fd);
    long outside = open_at(path, RDONLY);
    check("a file moved there after it was opened does not run",
          SC4(38 /* renameat */, AT_CWD, path, AT_CWD, "/data/apps/maptest/moved") == 0 && map(PAGE, RX, PRIVATE, outside, 0) == -13);
    SC1(SYS_close, outside);
    path = "/data/apps/maptest/code";
    fd = open_at(path, RDONLY);
    long text = map(PAGE, RX, PRIVATE, fd, 0), data = map(PAGE, RW, PRIVATE, fd, 0), plain = map(PAGE, R, PRIVATE, fd, 0);
    check("root's file that nobody else may write runs", !is_error(text) && protect(plain, PAGE, RX) == 0);
    check("a view that was writable never does", !is_error(data) && protect(data, PAGE, RX) == -13 &&
                                                 protect(data, PAGE, R) == 0 && protect(data, PAGE, RX) == -13);
    check("nor one made writable afterwards", protect(plain, PAGE, RW) == 0 && protect(plain, PAGE, RX) == -13);
    unmap(text, PAGE);
    unmap(data, PAGE);
    unmap(plain, PAGE);
    SC1(SYS_close, fd);
    SC3(53 /* fchmodat */, AT_CWD, path, 0666);
    fd = open_at(path, RDONLY);
    plain = map(PAGE, R, PRIVATE, fd, 0);
    check("a file that others may write does not run", map(PAGE, RX, PRIVATE, fd, 0) == -13 && protect(plain, PAGE, RX) == -13);
    unmap(plain, PAGE);

    SC2(C3_test_object, 9, CODE_PACKAGE | CODE_JIT);
    a = map(PAGE, WX, PRIVATE | ANON, -1, 0);
    check("with the right: writable and executable memory", !is_error(a));
    if (!is_error(a)) {
        uint32_t *code = (uint32_t *)a;
        code[0] = answer[0];
        code[1] = answer[1];
        __builtin___clear_cache((char *)code, (char *)(code + 2));
        check("in which generated code runs", ((int (*)(void))a)() == 42);
        unmap(a, PAGE);
    }
    check("files stay as they were", map(PAGE, RX, PRIVATE, fd, 0) == -13 && map(PAGE, WX, PRIVATE, fd, 0) == -13);
    SC1(SYS_close, fd);
    SC2(C3_test_object, 9, 0);
    SC3(SYS_unlinkat, AT_CWD, path, 0);
    SC3(SYS_unlinkat, AT_CWD, "/data/apps/maptest/moved", 0);
    SC3(SYS_unlinkat, AT_CWD, "/data/appsx/code", 0);
}

/* "maptest restrict": writable and executable memory keeps a process from restricting itself. A restricted
 * process has no output any more, so the exit code says how it went. */
static int restriction(void)
{
    enum { CODE_JIT = 2 };
    SC2(C3_test_object, 9, CODE_JIT);
    long a = map(PAGE, 7, PRIVATE | ANON, -1, 0);
    check("writable and executable memory", !is_error(a));
    check("a restriction is refused while it is there", SC1(C3_sbx_restrict, C3_RESTRICT_PLAYER) == -16);
    unmap(a, PAGE);
    if (SC1(C3_sbx_restrict, C3_RESTRICT_PLAYER) != 0) return 2;          /* given once it is gone */
    if (!is_error(map(PAGE, 7, PRIVATE | ANON, -1, 0))) return 3;          /* and no new one is made */
    return failed != 0;
}

/* What a large program does: a few thousand ranges, made one after another. Each mapping here has a range of its
 * own, and the second half is split further by mprotect(). */
#define MANY 4000

static void many(void)
{
    const char *path = "/tmp/maptest4";
    make_file(path, 4 * PAGE);
    long fd = open_at(path, RDONLY);
    static long at[MANY];
    int good = 0;
    long start = now_us(), first = 0;
    for (int i = 0; i < MANY; i++) {
        at[i] = map(2 * PAGE, R, PRIVATE, fd, (i % 3) * PAGE);
        good += !is_error(at[i]) && *(unsigned char *)at[i] == byte_at((i % 3) * PAGE);
        if (i == 1499) first = now_us() - start;
    }
    long all = now_us() - start;
    check("4000 mappings, one fault each", good == MANY);
    printf("       the first 1500 took %ld us, all %d took %ld us\n", first, MANY, all);
    start = now_us();
    int split = 0;
    for (int i = 0; i < 1500; i++) split += protect(at[i] + PAGE, PAGE, 0) == 0;
    check("1500 of them split by mprotect()", split == 1500);
    printf("       in %ld us\n", now_us() - start);
    int gone = 0;
    for (int i = 0; i < MANY; i++) gone += unmap(at[i], 2 * PAGE) == 0;
    check("and away again", gone == MANY);
    SC1(SYS_close, fd);
    SC3(SYS_unlinkat, AT_CWD, path, 0);
}

/* A line of /proc/meminfo, in kB */
static long meminfo_kb(const char *name)
{
    static char text[1024];
    long fd = open_at("/proc/meminfo", RDONLY), n = SC3(SYS_read, fd, text, sizeof(text) - 1);
    SC1(SYS_close, fd);
    text[n > 0 ? n : 0] = 0;
    const char *at = strstr(text, name);
    if (!at) return 0;
    for (at += strlen(name); *at == ' ';) at++;
    return atoi(at);
}

/* "maptest hoard": a program of the user's that takes anonymous memory until it is about to be refused, and keeps
 * it until it is killed */
static int hoard(void)
{
    /* what it may take, less a margin for its page tables: read first, a user's program may not open the file */
    long reserve = meminfo_kb("PagesTotal:") / 128;
    reserve = reserve < 4096 ? 4096 : reserve > 65536 ? 65536 : reserve;
    long take = meminfo_kb("PagesFree:") - reserve;
    take = (take - take / 256 - 2048) * 1024;
    SC1(C3_test_object, 12);
    long a = map(take, RW, PRIVATE | ANON, -1, 0);
    if (take <= 0 || is_error(a)) return 1;
    for (long at = 0; at < take; at += PAGE) *(volatile unsigned char *)(a + at) = 1;
    printf("maptest: hoards %ld MB\n", take >> 20);
    for (;;) {
        int64_t ts[2] = { 1, 0 };
        SC2(SYS_nanosleep, ts, 0);
    }
}

/* A file of holes costs no disk, and its mapped pages cannot be taken back */
static int hog(void)
{
    const char *path = "/tmp/maphog";
    long fd = open_at(path, RDWR | CREAT_TRUNC), len = 256L << 20, piece = 8L << 20;
    if (fd < 0 || SC2(SYS_ftruncate, fd, len)) return 1;
    /* first piece by piece: the pages stay cached, mapped by nobody, and count as free */
    for (long at = 0; at < len; at += piece) {
        long part = map(piece, R, PRIVATE, fd, at);
        if (is_error(part)) return 1;
        for (long i = 0; i < piece; i += PAGE) (void)*(volatile unsigned char *)(part + i);
        unmap(part, piece);
    }
    printf("maptest: piece by piece done\n");
    /* mapped all at once, and as many further files as it takes to ask for more than the machine can give */
    long ask = meminfo_kb("PagesFree:") * 1024 + (64L << 20), more = 3L << 30;
    unsigned sum = 0;
    for (char other[] = "/tmp/maphog0"; ask > 0; other[11]++) {
        long a = map(len, R, PRIVATE, fd, 0);
        if (is_error(a)) return 1;
        for (long at = 0; at < len; at += PAGE) sum += *(volatile unsigned char *)(a + at);
        ask -= len;
        if (ask <= 0) break;
        len = ask < more ? (ask + PAGE - 1) & ~(long)(PAGE - 1) : more;
        fd = open_at(other, RDWR | CREAT_TRUNC);
        if (fd < 0 || SC2(SYS_ftruncate, fd, len)) return 1;
        SC3(SYS_unlinkat, AT_CWD, other, 0);                /* it goes with the program */
    }
    printf("maptest: all of it was mapped (%u)\n", sum);
    return 0;
}

/* "maptest msync": how long writing back 16 MB of a shared mapping takes */
static int msync_time(void)
{
    const char *path = "/tmp/mapbench";
    long len = 16L << 20, fd = open_at(path, RDWR | CREAT_TRUNC);
    if (fd < 0 || SC2(SYS_ftruncate, fd, len)) return 1;
    long a = map(len, RW, SHARED, fd, 0);
    if (is_error(a)) return 1;
    for (long at = 0; at < len; at += PAGE) *(volatile unsigned char *)(a + at) = 1;
    long t[2], start, took;
    SC2(SYS_clock_gettime, 1, t);
    start = t[0] * 1000000 + t[1] / 1000;
    long r = SC3(SYS_msync, a, len, 4);
    SC2(SYS_clock_gettime, 1, t);
    took = t[0] * 1000000 + t[1] / 1000 - start;
    printf("maptest: msync of 16 MB: %ld, %ld ms\n", r, took / 1000);
    unmap(a, len);
    SC1(SYS_close, fd);
    SC3(SYS_unlinkat, AT_CWD, path, 0);
    return 0;
}

/* copy_file_range() and ioctl(FICLONE): the bytes, the positions, what is refused, and a mapping of the result */
static long copy_range(long in, long *off_in, long out, long *off_out, long len)
{
    return c3_syscall(285, in, (long)off_in, out, (long)off_out, len, 0);
}

static bool same(const char *path, long at, long from, long len)     /* [at, at+len) of path: the pattern from `from` */
{
    for (long i = at; i < at + len; i += i + 977 < at + len ? 977 : 1)
        if (file_byte(path, i) != byte_at(from + (i - at))) return false;
    return true;
}

static void copying(void)
{
    enum { SIZE = 5 * PAGE + 100, FICLONE_ = 0x40049409 };
    const char *a = "/tmp/copy-a", *b = "/tmp/copy-b";
    check("a source is made", make_file(a, SIZE));
    long in = open_at(a, RDONLY), out = open_at(b, RDWR | CREAT_TRUNC);
    long n = copy_range(in, 0, out, 0, 1 << 20);
    check("a whole file, more asked than there is", n == SIZE && same(b, 0, 0, SIZE));
    check("both positions moved", SC3(SYS_lseek, in, 0, 1) == SIZE && SC3(SYS_lseek, out, 0, 1) == SIZE);
    check("at the end nothing", copy_range(in, 0, out, 0, 100) == 0);
    long from = 10, to = SIZE + 3;                              /* neither on a block */
    long r = copy_range(in, &from, out, &to, 6000);
    check("by places, unaligned: the places move, the positions stay", r == 6000 && from == 6010 && to == SIZE + 6003 &&
          same(b, SIZE + 3, 10, 6000) && SC3(SYS_lseek, out, 0, 1) == SIZE);
    from = PAGE; to = 2 * PAGE;
    check("whole blocks in the middle", copy_range(in, &from, out, &to, 2 * PAGE) == 2 * PAGE &&
          same(b, 2 * PAGE, PAGE, 2 * PAGE) && same(b, 0, 0, 2 * PAGE));

    long m = map(2 * PAGE, R, SHARED, out, 0);
    const unsigned char *seen = (const unsigned char *)m;
    check("a mapping of the destination", !is_error(m) && seen[0] == byte_at(0));
    from = 3 * PAGE; to = 0;
    check("shows what is copied there", copy_range(in, &from, out, &to, PAGE) == PAGE && seen[0] == byte_at(3 * PAGE) &&
          seen[PAGE] == byte_at(PAGE));
    unmap(m, 2 * PAGE);

    long w = map(PAGE, RW, SHARED, out, 0);
    ((unsigned char *)w)[7] = 123;                              /* not written back yet */
    const char *c = "/tmp/copy-c";
    long third = open_at(c, RDWR | CREAT_TRUNC);
    from = 0;
    check("what a mapping wrote is copied", copy_range(out, &from, third, 0, PAGE) == PAGE && file_byte(c, 7) == 123);
    unmap(w, PAGE);

    from = 0; to = 10;
    check("overlapping ranges of one file are refused", copy_range(out, &from, out, &to, 100) == -22);
    check("a destination not open for writing is refused", copy_range(out, &from, in, &to, 100) == -9);
    long ap = open_at(c, WRONLY | 02000);
    check("so is one that only appends", copy_range(in, &from, ap, 0, 100) == -9);

    check("FICLONE makes a copy", SC3(SYS_ioctl, third, FICLONE_, in) == 0 && same(c, 0, 0, SIZE));
    long t2 = open_at(c, RDWR);
    check("that stays apart from the source", SC3(SYS_write, t2, "x", 1) == 1 && file_byte(c, 0) == 'x' && same(a, 0, 0, SIZE));
    check("FICLONE from a descriptor not open for reading is refused", SC3(SYS_ioctl, third, FICLONE_, ap) == -9);
    long fds[] = { in, out, third, ap, t2 };
    for (int i = 0; i < 5; i++) SC1(SYS_close, fds[i]);
    SC3(SYS_unlinkat, AT_CWD, a, 0);
    SC3(SYS_unlinkat, AT_CWD, b, 0);
    SC3(SYS_unlinkat, AT_CWD, c, 0);
}

/* read() and write() of more than one run, from buffers and to places that are not on a page or block boundary */
#define RUN (128L * 1024)
#define APPEND 02000
struct part { const void *base; long len; };

/* The byte at place i of a file of case `salt`: what was written over, else what the file had before */
static unsigned char run_byte(long i, long from, long len, int salt)
{
    return i >= from && i < from + len ? (unsigned char)(byte_at(i - from) + salt) : byte_at(i);
}

/* The whole file, `size` bytes, in pieces of one block from a page of our own: the plain way through the kernel */
static bool file_holds(long fd, long size, long from, long len, int salt)
{
    static unsigned char block[PAGE] __attribute__((aligned(PAGE)));
    long at = 0, n;
    if (SC3(SYS_lseek, fd, 0, 0) != 0) return false;
    while ((n = SC3(SYS_read, fd, block, PAGE)) > 0)
        for (long i = 0; i < n; i++, at++) if (block[i] != run_byte(at, from, len, salt)) return false;
    return at == size;
}

static void runs(void)
{
    enum { LONGEST = 3 * RUN + 777, ROOM = LONGEST + 4 * PAGE };
    static const long in_page[] = { 0, 1, 16, PAGE - 1 };
    static const long places[] = { 0, 1, PAGE - 1, RUN - 1 };
    static const long lengths[] = { 1, PAGE + 1, RUN, RUN + 1, LONGEST };
    const char *path = "/tmp/maptest-runs";
    /* two buffers: pages touched in order mostly lie in a row, touched backwards they do not */
    unsigned char *straight = (unsigned char *)map(ROOM, RW, PRIVATE | ANON, -1, 0);
    unsigned char *scattered = (unsigned char *)map(ROOM, RW, PRIVATE | ANON, -1, 0);
    check("buffers for long runs", !is_error((long)straight) && !is_error((long)scattered));
    if (is_error((long)straight) || is_error((long)scattered)) return;
    for (long i = 0; i < ROOM; i += PAGE) straight[i] = 0;
    for (long i = ROOM - PAGE; i >= 0; i -= PAGE) scattered[i] = 0;

    bool wrote = true, read_back = true, placed = true;
    int salt = 0;
    for (int b = 0; b < 2; b++)
        for (int o = 0; o < 4; o++)
            for (int p = 0; p < 4; p++)
                for (int l = 0; l < 5; l++) {
                    unsigned char *buf = (b ? scattered : straight) + PAGE + in_page[o];
                    long from = places[p], len = lengths[l], size = from + len + PAGE;
                    bool by_place = salt & 1;                           /* pread and pwrite every other case */
                    salt++;
                    long fd = open_at(path, RDWR | CREAT_TRUNC);
                    for (long done = 0; done < size; ) {                /* the file before */
                        long n = size - done < RUN / 2 ? size - done : RUN / 2;
                        for (long i = 0; i < n; i++) buf[i] = byte_at(done + i);
                        if (SC3(SYS_write, fd, buf, n) != n) { wrote = false; break; }
                        done += n;
                    }
                    for (long i = 0; i < len; i++) buf[i] = (unsigned char)(byte_at(i) + salt);
                    SC3(SYS_lseek, fd, by_place ? 7 : from, 0);
                    long n = by_place ? SC4(SYS_pwrite64, fd, buf, len, from) : SC3(SYS_write, fd, buf, len);
                    wrote &= n == len && SC3(SYS_lseek, fd, 0, 1) == (by_place ? 7 : from + len);
                    wrote &= file_holds(fd, size, from, len, salt);

                    /* back into the same buffer, with more asked than the file still has in the longer cases */
                    long ask = salt % 3 ? len : len + 2 * PAGE, want = ask < size - from ? ask : size - from;
                    for (long i = -PAGE; i < ask + 16 && buf + i < (b ? scattered : straight) + ROOM; i++) buf[i] = 0xEE;
                    SC3(SYS_lseek, fd, by_place ? 7 : from, 0);
                    n = by_place ? SC4(SYS_pread64, fd, buf, ask, from) : SC3(SYS_read, fd, buf, ask);
                    placed &= n == want && SC3(SYS_lseek, fd, 0, 1) == (by_place ? 7 : from + want);
                    for (long i = 0; i < want; i++) read_back &= buf[i] == run_byte(from + i, from, len, salt);
                    read_back &= buf[-1] == 0xEE && buf[want] == 0xEE;
                    SC1(SYS_close, fd);
                }
    check("long writes from unaligned buffers to unaligned places", wrote);
    check("long reads of them, nothing around the buffer touched", read_back);
    check("counts and positions, at the end of the file too", placed);

    /* a short part first, then a long one that starts inside a block; then the same appended */
    unsigned char *buf = straight + PAGE + 16;
    long len = RUN * 2 + 100, head = 9;
    for (long i = 0; i < head + len; i++) buf[i] = byte_at(i);
    struct part two[] = { { buf, head }, { buf + head, len } };
    long fd = open_at(path, RDWR | CREAT_TRUNC);
    bool ok = SC3(SYS_writev, fd, two, 2) == head + len && file_holds(fd, head + len, 0, 0, 0);
    for (long i = 0; i < head + len; i++) buf[i] = 0;
    SC3(SYS_lseek, fd, 0, 0);
    ok &= SC3(SYS_readv, fd, two, 2) == head + len && holds(buf, 0, 0, head + len);
    check("writev and readv with a short first part", ok);
    SC1(SYS_close, fd);

    fd = open_at(path, WRONLY | APPEND);
    for (long i = 0; i < len; i++) buf[i] = (unsigned char)(byte_at(i) + 1);
    ok = SC3(SYS_write, fd, buf, len) == len;
    SC1(SYS_close, fd);
    fd = open_at(path, RDONLY);
    check("a long appending write", ok && file_holds(fd, head + 2 * len, head + len, len, 1));
    SC1(SYS_close, fd);
    SC3(SYS_unlinkat, AT_CWD, path, 0);
    unmap((long)straight, ROOM);
    unmap((long)scattered, ROOM);
}

/* A shared mapping that only reads, made while another thread writes and truncates the same file: what is written
 * once the mapping is there must show in it. (A mapping that is not counted yet when write() looks would keep a page
 * the cache has dropped.) */
enum { RACE_PAGES = 4, RACE_ROUNDS = 1000, RACE_MS = 2000 };
static volatile int race_hold, race_held, race_stop;

static void *race_writer(void *arg)
{
    long fd = (long)arg;
    for (uint32_t n = 1; !race_stop; n++) {
        if (race_hold) {
            race_held = 1;
            while (race_hold && !race_stop) SC0(SYS_sched_yield);
            race_held = 0;
            continue;
        }
        /* inside the last page, so that every mapped page stays within the file */
        if (n % 4 == 0) SC2(SYS_ftruncate, fd, n % 8 ? RACE_PAGES * PAGE : (RACE_PAGES - 1) * PAGE + 100);
        SC4(SYS_pwrite64, fd, &n, sizeof(n), (long)(n % RACE_PAGES) * PAGE);
    }
    return NULL;
}

static void racing(void)
{
    const char *path = "/tmp/maptest-race";
    check("a file to race on", make_file(path, RACE_PAGES * PAGE));
    long fd = open_at(path, RDWR), ro = open_at(path, RDONLY);
    race_hold = race_held = race_stop = 0;
    struct c3_thread *writer;
    if (c3_thread_create(&writer, race_writer, (void *)fd, 0)) { check("a second thread", false); return; }
    bool mapped = true, seen = true;
    long end = now_us() + RACE_MS * 1000L;
    for (uint32_t round = 0; round < RACE_ROUNDS && now_us() < end && mapped && seen; round++) {
        long m = map(RACE_PAGES * PAGE, R, SHARED, ro, 0);
        if (is_error(m)) { mapped = false; break; }
        const volatile uint32_t *word = (const volatile uint32_t *)m;
        for (int i = 0; i < RACE_PAGES; i++) (void)word[i * PAGE / 4];
        race_hold = 1;
        while (!race_held) SC0(SYS_sched_yield);
        SC2(SYS_ftruncate, fd, RACE_PAGES * PAGE);
        for (int i = 0; i < RACE_PAGES; i++) {
            uint32_t mark = 0x80000000u | round << 2 | (uint32_t)i;
            SC4(SYS_pwrite64, fd, &mark, sizeof(mark), (long)i * PAGE);
            seen &= word[i * PAGE / 4] == mark;
        }
        unmap(m, RACE_PAGES * PAGE);
        race_hold = 0;
        while (race_held) SC0(SYS_sched_yield);
    }
    race_stop = 1;
    c3_thread_join(writer);
    check("mappings made while the file is written and truncated", mapped);
    check("show what is written afterwards", seen);
    SC1(SYS_close, fd);
    SC1(SYS_close, ro);
    SC3(SYS_unlinkat, AT_CWD, path, 0);
}

/* "maptest bench write|seq|some|rand": how long first touches of a mapped file take when it comes from the disk. Write
 * the file, restart the machine (so that nothing of it is cached) and run one of the others. */
static int bench(const char *how)
{
    const char *path = "/var/mapbench";
    enum { PAGES = 16384 };                 /* 64 MB */
    if (how[0] == 'w') {
        bool ok = make_file(path, (long)PAGES * PAGE);
        printf("maptest: bench file %s\n", ok ? "written" : "NOT written");
        return !ok;
    }
    long fd = open_at(path, RDONLY);
    long a = fd < 0 ? fd : map((long)PAGES * PAGE, R, PRIVATE, fd, 0);
    if (is_error(a)) { printf("maptest: no bench file (%ld)\n", a); return 1; }
    const volatile unsigned char *m = (const volatile unsigned char *)a;
    unsigned seed = 1, sum = 0, touched = 0;
    long start = now_us();
    if (how[0] == 's' && how[1] == 'e') {           /* seq: every page in order */
        for (long i = 0; i < PAGES; i++, touched++) sum += m[i * PAGE];
    } else if (how[0] == 's') {                     /* some: 512 places, 24 pages in order at each */
        for (int k = 0; k < 512; k++) {
            seed = seed * 1103515245u + 12345;
            long at = (seed >> 8) % (PAGES - 24);
            for (int i = 0; i < 24; i++, touched++) sum += m[(at + i) * PAGE];
        }
    } else {                                        /* rand: 2000 single pages */
        for (int k = 0; k < 2000; k++, touched++) {
            seed = seed * 1103515245u + 12345;
            sum += m[(long)((seed >> 8) % PAGES) * PAGE];
        }
    }
    long took = now_us() - start;
    printf("maptest: bench %s: %u pages in %ld ms (sum %u)\n", how, touched, took / 1000, sum);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc > 2 && argv[1][0] == 'b') return bench(argv[2]);
    if (argc > 1 && argv[1][0] == 'k') return keep(false);
    if (argc > 1 && argv[1][0] == 's') return keep(true);
    if (argc > 1 && argv[1][0] == 'c') return kept();
    if (argc > 1 && argv[1][0] == 'f') return full_disk();
    if (argc > 1 && argv[1][0] == 'd') return dirty();
    if (argc > 1 && argv[1][0] == 'o') return also_fsync();
    if (argc > 1 && argv[1][0] == 'v') return verify();
    if (argc > 1 && argv[1][0] == 'r') return restriction();
    if (argc > 1 && argv[1][0] == 'm') return msync_time();
    if (argc > 1 && !strcmp(argv[1], "hoard")) return hoard();
    if (argc > 1 && argv[1][0] == 'h') return hog();
    contents();
    cached();
    allocated();
    copying();
    runs();
    racing();
    removed();
    removed_first();
    shared();
    written();
    unhappy();
    unread_errors();
    refusals();
    code();
    numbers();
    generated();
    many();
    discard();
    if (failed) printf("maptest: %d FAILED\n", failed);
    else printf("maptest: all passed\n");
    return failed != 0;
}
