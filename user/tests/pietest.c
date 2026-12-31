/* TEST PROGRAM (user/tests): a static-PIE program as another toolchain makes one, driven by tools/proc-test.py.
 * No libc3: it starts itself the way musl does, from the stack the kernel leaves. It reads the auxiliary
 * vector, applies its own relocations, sets up its thread-local storage from PT_TLS and makes PT_GNU_RELRO
 * read-only. Prints one line per check and "pietest: all passed". */
#include "pie.h"        /* user/tests/arch/<arch>/ */

typedef unsigned long u64;

struct phdr { unsigned type, flags; u64 offset, vaddr, paddr, filesz, memsz, align; };
struct dyn { long tag; u64 val; };
struct rela { u64 offset, info; long addend; };
enum { PT_LOAD = 1, PT_DYNAMIC = 2, PT_TLS = 7, PT_GNU_RELRO = 0x6474e552, DT_RELA = 7, DT_RELASZ = 8 };

/* Hidden: reached relative to the program counter, never through the not yet relocated GOT */
extern struct dyn _DYNAMIC[] __attribute__((visibility("hidden")));
void _start(void) __attribute__((visibility("hidden")));

static long sys3(long n, long a, long b, long c) { return c3_syscall(n, a, b, c, 0, 0, 0); }

static unsigned length(const char *s) { unsigned n = 0; while (s[n]) n++; return n; }
static void say(const char *s) { sys3(64 /* write */, 1, (long)s, length(s)); }

static int bad;
static void check(const char *what, int ok)
{
    say(ok ? "  ok   " : "  FAIL ");
    say(what);
    say("\n");
    bad += !ok;
}

static __thread long tls_set = 42;
static __thread long tls_zero;
static const char *const words[] = { "alpha", "beta" };            /* needs relocation, then read-only */

__attribute__((noreturn, used)) static void run(u64 *sp)
{
    static u64 aux[48];                                             /* zero: it is in .bss */
    u64 argc = sp[0], *p = sp + 1 + argc + 1;
    while (*p++) { }                                                /* the environment */
    for (; p[0]; p += 2) if (p[0] < 48) aux[p[0]] = p[1];

    const struct phdr *ph = (const struct phdr *)aux[3], *tls = 0, *relro = 0, *dynamic = 0;
    for (u64 i = 0; ph && i < aux[5]; i++) {
        if (ph[i].type == PT_TLS) tls = &ph[i];
        if (ph[i].type == PT_GNU_RELRO) relro = &ph[i];
        if (ph[i].type == PT_DYNAMIC) dynamic = &ph[i];
    }
    if (!dynamic) {                                                 /* lowexec, needsinterp: never get here */
        say("pietest: not loaded as position independent\n");
        sys3(94, 1, 0, 0);
    }
    u64 base = (u64)_DYNAMIC - dynamic->vaddr;

    const struct rela *rela = 0;
    u64 relasz = 0;
    for (const struct dyn *d = _DYNAMIC; d->tag; d++) {
        if (d->tag == DT_RELA) rela = (const struct rela *)(base + d->val);
        if (d->tag == DT_RELASZ) relasz = d->val;
    }
    for (u64 i = 0; rela && i < relasz / sizeof(*rela); i++)
        if ((rela[i].info & 0xffffffff) == PIE_RELATIVE) *(u64 *)(base + rela[i].offset) = base + rela[i].addend;

    check("loaded in the program area at a page boundary", base >= PIE_LOW && !(base & 4095));
    u64 align = 4096, filled = 1;
    for (u64 i = 0; ph && i < aux[5]; i++) {
        if (ph[i].type != PT_LOAD) continue;
        if (ph[i].align > align) align = ph[i].align;
        const char *at = (const char *)(base + ph[i].vaddr);        /* the first byte is the file's, mapped there */
        if (ph[i].offset == 0) filled &= at[0] == 0x7f && at[1] == 'E';
    }
    check("the base has the alignment of the segments", !(base & (align - 1)));
    check("the file's start is where the base says", filled);
    check("AT_PHDR, AT_PHENT, AT_PHNUM", ph && aux[4] == sizeof(struct phdr) && aux[5] >= 3);
    check("AT_ENTRY is the start, with the base", aux[9] == (u64)_start);
    check("AT_PAGESZ, AT_CLKTCK, AT_BASE, AT_SECURE", aux[6] == 4096 && aux[17] == 100 && !aux[7] && !aux[23]);
    check("AT_UID, AT_EUID, AT_GID, AT_EGID", aux[11] == aux[12] && aux[13] == aux[14]
                                              && aux[11] == (u64)sys3(174, 0, 0, 0));
    check("AT_HWCAP: FP and SIMD", (aux[16] & PIE_HWCAP) == PIE_HWCAP);
    const unsigned char *rnd = (const unsigned char *)aux[25];
    int sum = 0;
    for (int i = 0; rnd && i < 16; i++) sum |= rnd[i];
    check("AT_RANDOM", sum != 0);
    const char *exe = (const char *)aux[31];
    check("AT_EXECFN names the program", exe && length(exe) >= 7 && exe[length(exe) - 7] == 'p');
    check("relocated pointers", words[0][0] == 'a' && words[1][0] == 'b');

    static __attribute__((aligned(64))) char area[256];
    int have_tls = tls && tls->align <= 64 && tls->memsz <= sizeof(area) - 64;
    if (have_tls) {
        char *block = pie_tls(area, tls->memsz, tls->align);
        const char *image = (const char *)(base + tls->vaddr);
        for (u64 i = 0; i < tls->filesz; i++) block[i] = image[i];
    }
    check("PT_TLS found", have_tls);
    if (have_tls) {
        check("thread-local values", tls_set == 42 && tls_zero == 0);
        tls_zero = 7;
        long ts[2] = { 0, 20000000 };
        sys3(101 /* nanosleep */, (long)ts, 0, 0);
        check("and they stay across a sleep", tls_set == 42 && tls_zero == 7);
    }

    u64 from = relro ? (base + relro->vaddr) & ~4095ul : 0;
    u64 bytes = relro ? ((base + relro->vaddr + relro->memsz) & ~4095ul) - from : 0;
    check("PT_GNU_RELRO can be made read-only", relro && sys3(226 /* mprotect */, from, bytes, 1) == 0);
    check("still readable", words[1][1] == 'e');
    check("the code cannot be made writable", sys3(226, (long)((u64)_start & ~4095ul), 4096, 3) < 0);
    check("an unknown system call is -ENOSYS", sys3(999, 0, 0, 0) == -38 && sys3(999, 0, 0, 0) == -38);

    char hex[] = "pietest: base 0000000000000000\n";
    for (int i = 0; i < 16; i++) hex[14 + i] = "0123456789abcdef"[(base >> (60 - 4 * i)) & 15];
    say(hex);
    say(bad ? "pietest: FAILED\n" : "pietest: all passed\n");
    sys3(94 /* exit_group */, bad != 0, 0, 0);
    __builtin_unreachable();
}
