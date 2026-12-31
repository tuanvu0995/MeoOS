/* TEST PROGRAM (user/tests): stands in for a dynamic linker from outside the system, for loadertest.c. It is what
 * runs first in outloader: it checks what the process may do, says so on descriptor 1 and ends, without ever
 * starting the program. No libc3, like pietest.c. */
#include "pie.h"        /* user/tests/arch/<arch>/ */

typedef unsigned long u64;

void _start(void) __attribute__((visibility("hidden")));
extern const char __ehdr_start[] __attribute__((visibility("hidden")));    /* the linker's: where the file begins */

static long sys6(long n, long a, long b, long c, long d, long e, long f) { return c3_syscall(n, a, b, c, d, e, f); }

static int bad;
static void check(const char *what, int ok)
{
    const char *parts[] = { ok ? "  ok   loader: " : "  FAIL loader: ", what, "\n" };
    for (int i = 0; i < 3; i++) {
        unsigned n = 0;
        while (parts[i][n]) n++;
        sys6(64 /* write */, 1, (long)parts[i], n, 0, 0, 0);
    }
    bad += !ok;
}

/* an anonymous private mapping of one page with these PROT_* bits */
static long anonymous(long prot) { return sys6(222 /* mmap */, 0, 4096, prot, 0x22, -1, 0); }

__attribute__((noreturn, used)) static void run(u64 *sp)
{
    u64 argc = sp[0], *p = sp + 1 + argc + 1, phdr = 0;
    while (*p++) { }                                                /* the environment */
    for (; p[0]; p += 2) if (p[0] == 3 /* AT_PHDR */) phdr = p[1];
    check("it runs", 1);
    /* outloader and this file are linked with 2 MB segments; program headers follow the 64 byte ELF header */
    check("it is loaded at its alignment", !((u64)__ehdr_start & 0x1fffff));
    check("and so is the program", phdr && !((phdr - 64) & 0x1fffff));
    check("no memory that is writable and executable", anonymous(7) < 0);
    long at = anonymous(3);
    check("written memory does not become code", at > 0 && sys6(226 /* mprotect */, at, 4096, 5, 0, 0, 0) < 0);
    check("no path is opened", sys6(56 /* openat */, -100, (long)"/etc/passwd", 0, 0, 0, 0) < 0);
    sys6(94 /* exit_group */, bad != 0, 0, 0, 0, 0, 0);
    __builtin_unreachable();
}
