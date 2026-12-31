/* Probe of C3_tz_table, the call that gives every program the time zone table (include/c3os_syscall.h), used by
 * tools/tz-sandbox-test.py. It calls the kernel as a hostile program would and prints one line:
 *     tzcall: ok len=<bytes> reload=<result> old=<result>
 * "reload" and "old" are what C3_sys_ctl answers (time zone reload, and the operation the table had there): a
 * system app gets 0 and -EINVAL, a sandboxed one -EACCES twice. A failed check prints "tzcall: FAIL <check>". */
#include "c3os.h"
#include "c3sys.h"
#include "c3os_syscall.h"

#define EFAULT_ (-14)
#define PAGE 4096
#define PROT_RW 3               /* PROT_READ | PROT_WRITE */
#define MAP_ANON_PRIVATE 0x22

static int failed;

static void check(const char *what, int ok)
{
    if (!ok) { printf("tzcall: FAIL %s\n", what); failed = 1; }
}

static long table(void *out, long max) { return SC2(C3_tz_table, out, max); }

static int all_are(const unsigned char *p, int n, unsigned char v)
{
    for (int i = 0; i < n; i++) if (p[i] != v) return 0;
    return 1;
}

int main(void)
{
    static const unsigned char constant[64] = { 1 };
    long len = table(NULL, 0);
    check("size", len > 1024 && len < 1 << 20);
    if (failed) return 1;

    unsigned char *full = malloc((size_t)len + 16), small[32];
    if (!full) return 1;
    memset(full, 0xAA, (size_t)len + 16);
    check("whole table", table(full, len) == len);
    check("nothing past the table", all_are(full + len, 16, 0xAA));

    memset(small, 0xAA, sizeof(small));
    check("short read returns the size", table(small, 16) == len);
    check("short read copies the start", !memcmp(small, full, 16));
    check("short read stops at max", all_are(small + 16, 16, 0xAA));

    memset(small, 0xAA, sizeof(small));
    check("max 0", table(small, 0) == len);
    check("max -1", table(small, -1) == len);
    check("max most negative", table(small, (long)(1UL << 63)) == len);
    check("no byte written without room", all_are(small, sizeof(small), 0xAA));
    check("max huge is cut to the table", table(full, 1L << 62) == len && all_are(full + len, 16, 0xAA));

    check("null pointer", table(NULL, len) == EFAULT_);
    check("low kernel address", table((void *)0x1000, len) == EFAULT_);
    check("high address", table((void *)0xFFFF000000000000UL, len) == EFAULT_);
    check("address that wraps", table((void *)~15UL, len) == EFAULT_);
    check("read-only data", table((void *)constant, len) == EFAULT_ && constant[0] == 1);
    check("program code", table((void *)(uintptr_t)main, len) == EFAULT_);

    long pages = c3_syscall(SYS_mmap, 0, 2 * PAGE, PROT_RW, MAP_ANON_PRIVATE, -1, 0);
    check("mmap", pages > 0);
    if (pages > 0) {
        SC2(SYS_munmap, pages + PAGE, PAGE);
        check("runs into unmapped memory", table((void *)(pages + PAGE - 8), len) == EFAULT_);
    }

    struct c3_call batch[1] = { { .nr = C3_tz_table, .arg = { (uint64_t)(uintptr_t)small, 16 } } };
    check("in a batch", c3_batch(batch, 1) >= 0 && batch[0].result == len);

    long reload = SC1(C3_sys_ctl, C3_SYS_TZ_RELOAD);
    long old = SC3(C3_sys_ctl, 9, full, len);
    if (!failed) printf("tzcall: ok len=%d reload=%d old=%d\n", (int)len, (int)reload, (int)old);
    return failed;
}
