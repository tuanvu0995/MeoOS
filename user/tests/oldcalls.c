/* TEST PROGRAM (make TESTS=1, tools/proc-test.py, amd64): the calls that only x86-64 Linux has
 * (arch/x86_64/compat.c), made by their own numbers as a C library of another toolchain makes them. */
#include "c3os.h"
#include "c3sys.h"

#ifdef __x86_64__
static long raw(long nr, long a, long b, long c, long d, long e)
{
    long r;
    register long r10 __asm__("r10") = d, r8 __asm__("r8") = e;
    __asm__ volatile("syscall" : "=a"(r) : "a"(nr), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8) : "rcx", "r11", "memory");
    return r;
}
#define RAW(nr, a, b, c, d, e) raw(nr, (long)(a), (long)(b), (long)(c), (long)(d), (long)(e))
#define R1(nr, a)          RAW(nr, a, 0, 0, 0, 0)
#define R2(nr, a, b)       RAW(nr, a, b, 0, 0, 0)

/* as vfork() of a C library: the return address is off the stack the child goes on to use */
__attribute__((naked)) static long old_vfork(void)
{
    __asm__("pop %rdx\n\tmov $58, %eax\n\tsyscall\n\tpush %rdx\n\tret");
}

static int bad;
#define CHECK(what, ok) do { if (ok) printf("  ok   %s\n", what); else { printf("  FAIL %s\n", what); bad++; } } while (0)

static volatile int child_wrote;

int main(void)
{
    uint8_t st[144];
    char text[4];
    CHECK("mkdir", !R2(83, "/tmp/oc", 0755));
    long fd = R2(85 /* creat */, "/tmp/oc/a", 0644);
    CHECK("creat", fd >= 0 && RAW(1, fd, "hi", 2, 0, 0) == 2 && !R1(3, fd));
    CHECK("link", !R2(86, "/tmp/oc/a", "/tmp/oc/b"));
    CHECK("link: the name is taken", R2(86, "/tmp/oc/a", "/tmp/oc/b") == -17);
    CHECK("stat and lstat", !R2(4, "/tmp/oc/b", st) && !R2(6, "/tmp/oc/b", st));
    CHECK("chmod and access", !R2(90, "/tmp/oc/a", 0600) && !R2(21, "/tmp/oc/a", 4));
    CHECK("readlink of a file", RAW(89, "/tmp/oc/a", text, sizeof(text), 0, 0) == -22);
    CHECK("rename", !R2(82, "/tmp/oc/b", "/tmp/oc/c"));
    fd = R2(2, "/tmp/oc/c", 0);
    CHECK("open", fd >= 0 && RAW(0, fd, text, sizeof(text), 0, 0) == 2 && text[0] == 'h' && !R1(3, fd));
    CHECK("unlink and rmdir", !R1(87, "/tmp/oc/a") && !R1(87, "/tmp/oc/c") && !R1(84, "/tmp/oc"));

    int p[2];
    CHECK("pipe", !R1(22, p));
    CHECK("dup2", R2(33, p[0], 20) == 20 && R2(33, p[0], p[0]) == p[0]);
    uint64_t set = 1ull << p[0];
    int64_t tv[2] = { 0, 20000 };
    CHECK("select: time is up", RAW(23, p[1] + 1, &set, 0, 0, tv) == 0 && !set);
    set = 1ull << p[0];
    CHECK("select: data", RAW(1, p[1], "x", 1, 0, 0) == 1 && RAW(23, p[1] + 1, &set, 0, 0, 0) == 1 && set == 1ull << p[0]);
    tv[0] = -1;
    CHECK("select: a negative time", RAW(23, 0, 0, 0, 0, tv) == -22);

    long pid = old_vfork();
    if (!pid) {
        child_wrote = 1;
        R1(60 /* exit */, 3);
    }
    int status = -1;
    CHECK("vfork: the parent waited, one memory", pid > 0 && child_wrote == 1);
    CHECK("vfork: the child's end", waitpid((int)pid, &status, 0) == pid && status == 3 << 8);
    printf(bad ? "oldcalls: %d failed\n" : "oldcalls: all passed\n", bad);
    return bad != 0;
}
#else
int main(void)
{
    printf("oldcalls: x86-64 only\n");
    return 0;
}
#endif
