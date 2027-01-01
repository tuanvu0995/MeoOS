/* TEST PROGRAM (user/tests): a static program with fixed addresses, linked at 2 MB as other toolchains link a
 * non-PIE program, driven by tools/proc-test.py. No libc3. It runs in the low window (include/mm.h): its data,
 * its heap after the image and a fork()ed copy of both. Prints "lowfix: all passed". */
#include "c3sys.h"

typedef unsigned long u64;

static long sys4(long n, long a, long b, long c, long d) { return c3_syscall(n, a, b, c, d, 0, 0); }

static unsigned length(const char *s) { unsigned n = 0; while (s[n]) n++; return n; }
static void say(const char *s) { sys4(64 /* write */, 1, (long)s, length(s), 0); }

static int bad;
static void check(const char *what, int ok)
{
    say(ok ? "  ok   " : "  FAIL ");
    say(what);
    say("\n");
    bad += !ok;
}

static volatile long data = 1;

#ifdef __x86_64__
__attribute__((force_align_arg_pointer))        /* entered without the return address a function expects */
#endif
void _start(void)
{
    u64 here = (u64)&data;
    check("loaded where it was linked", here >= 0x200000 && here < 0x40000000);

    long brk = sys4(214 /* brk */, 0, 0, 0, 0);
    long more = sys4(214, brk + (64 << 20), 0, 0, 0);
    check("the heap follows the image and grows", brk > (long)here && brk < 0x40000000 && more == brk + (64 << 20));
    volatile char *heap = (volatile char *)brk;
    heap[0] = 1;
    heap[(64 << 20) - 1] = 1;
    check("but not past the low window", sys4(214, 0x40000000L + 4096, 0, 0, 0) == more);

    long pid = sys4(220 /* clone */, 17 /* SIGCHLD: fork */, 0, 0, 0);
    if (!pid) {
        int same = data == 1 && heap[0] == 1;
        data = 2;
        heap[0] = 2;
        sys4(94 /* exit_group */, same ? 7 : 1, 0, 0, 0);
    }
    int status = 0;
    check("a fork has a copy of both", pid > 0 && sys4(260 /* wait4 */, pid, (long)&status, 0, 0) == pid
                                       && status == 7 << 8);
    check("and its writes are its own", data == 1 && heap[0] == 1);

    /* "/proc/self/fd/<n>" stands for the open file, but is not a name by which it can be removed */
    char link[] = "/proc/self/fd/0";
    long fd = sys4(56 /* openat */, -100 /* AT_FDCWD */, (long)"/tmp/lowfix", 0102 /* O_CREAT | O_RDWR */, 0600);
    link[sizeof(link) - 2] = (char)('0' + fd);
    long again = fd > 0 && fd < 10 ? sys4(56, -100, (long)link, 0, 0) : -1;
    check("a descriptor's path opens its file", again > 0);
    check("and cannot remove it", sys4(35 /* unlinkat */, -100, (long)link, 0, 0) == -1 /* EPERM */
                                  && sys4(35, -100, (long)"/tmp/lowfix", 0, 0) == 0);
    long dir = sys4(56, -100, (long)"/tmp", 0, 0);
    link[sizeof(link) - 2] = (char)('0' + dir);
    check("a folder's path can be gone into", dir > 0 && dir < 10 && sys4(49 /* chdir */, (long)link, 0, 0, 0) == 0);
    long usage[18];
    check("getrusage answers", sys4(165 /* getrusage */, 0, (long)usage, 0, 0) == 0);

    say(bad ? "lowfix: FAILED\n" : "lowfix: all passed\n");
    sys4(94, bad != 0, 0, 0, 0);
    __builtin_unreachable();
}
