/* The memory range table (arch/x86_64/ramrange.c) with maps no test machine has: make -C tests/host */
#include "ramrange.h"
#include "test.h"
#include <stdlib.h>

#define CAP 256
#define GB  (1ull << 30)
#define MB  (1ull << 20)

static uint64_t usable(const struct boot_mem *m, uint32_t n)
{
    uint64_t sum = 0;
    for (uint32_t i = 0; i < n; i++) if (m[i].type == BOOT_MEM_USABLE) sum += m[i].size;
    return sum;
}

static bool clean(const struct boot_mem *m, uint32_t n)         /* sorted, no overlaps, nothing empty */
{
    for (uint32_t i = 0; i < n; i++)
        if (!m[i].size || (i && m[i].base < m[i - 1].base + m[i - 1].size)) return false;
    return true;
}

static uint64_t half(void *ctx, uint64_t lo, uint64_t hi)       /* a mapper that runs out in one piece */
{
    uint64_t at = *(uint64_t *)ctx;
    return lo <= at && at < hi ? at : hi;
}

static void big_machine(void)
{
    static struct boot_mem m[CAP];
    static struct ram_span out[2 * CAP];
    uint32_t n = 0;
    uint64_t lost = 0, left = 0;
    SECTION("128 GB, unsorted, with holes");
    lost += ram_add(m, &n, CAP, 4 * GB, 124 * GB, BOOT_MEM_USABLE);
    lost += ram_add(m, &n, CAP, 3 * GB, 64 * MB, BOOT_MEM_RESERVED);
    lost += ram_add(m, &n, CAP, 1 * MB, 3 * GB - 1 * MB, BOOT_MEM_USABLE);
    lost += ram_add(m, &n, CAP, 0, 640 * 1024, BOOT_MEM_USABLE);
    lost += ram_clean(m, &n, CAP);
    CHECK(!lost && clean(m, n) && usable(m, n) == 128 * GB - 1 * GB - 1 * MB + 640 * 1024);
    struct ram_span taken[2] = { { 2 * MB, 11 * MB }, { 64 * MB, 192 * MB } };
    unsigned c = ram_pieces(m, n, taken, 2, out, 2 * CAP, NULL, NULL, &left);
    uint64_t sum = 0;
    for (unsigned i = 0; i < c; i++) {
        sum += out[i].hi - out[i].lo;
        for (int t = 0; t < 2; t++) CHECK(out[i].hi <= taken[t].lo || out[i].lo >= taken[t].hi);
    }
    CHECK(!left && sum == usable(m, n) - 640 * 1024 - 9 * MB - 128 * MB);
    CHECK(c && out[c - 1].hi == 128 * GB && out[0].lo == 1 * MB);

    SECTION("the mapper runs out half way");
    uint64_t at = 64 * GB;
    left = 0;
    c = ram_pieces(m, n, taken, 2, out, 2 * CAP, half, &at, &left);
    CHECK(c && out[c - 1].hi == 64 * GB && left == 64 * GB);
}

static void many_pieces(void)
{
    static struct boot_mem m[CAP];
    uint32_t n = 0;
    uint64_t lost = 0;
    SECTION("300 small pieces do not push out a large one");
    for (unsigned i = 0; i < 300; i++)                          /* 2 MB each, with a hole after each */
        lost += ram_add(m, &n, CAP, 16 * MB + i * 4 * MB, 2 * MB, BOOT_MEM_USABLE);
    lost += ram_add(m, &n, CAP, 4 * GB, 60 * GB, BOOT_MEM_USABLE);
    lost += ram_clean(m, &n, CAP);
    bool kept = false;
    for (uint32_t i = 0; i < n; i++) kept |= m[i].base == 4 * GB && m[i].size == 60 * GB;
    CHECK(kept && n <= CAP && clean(m, n));
    CHECK(usable(m, n) + lost == 60 * GB + 600 * MB);
    CHECK(lost == 45 * 2 * MB);

    SECTION("reserved entries give way to usable ones");
    n = 0;
    for (unsigned i = 0; i < CAP; i++) ram_add(m, &n, CAP, GB + i * 4 * MB, MB, BOOT_MEM_RESERVED);
    CHECK(n == CAP && ram_add(m, &n, CAP, 8 * GB, GB, BOOT_MEM_USABLE) == 0 && usable(m, n) == GB);

    SECTION("overlaps: what is not usable wins");
    n = 0;
    ram_add(m, &n, CAP, 16 * MB, 64 * MB, BOOT_MEM_USABLE);
    ram_add(m, &n, CAP, 32 * MB, 64 * MB, BOOT_MEM_USABLE);
    ram_add(m, &n, CAP, 40 * MB, 8 * MB, BOOT_MEM_ACPI_NVS);
    CHECK(ram_clean(m, &n, CAP) == 0 && clean(m, n) && usable(m, n) == 72 * MB);
    CHECK(ram_reserve(m, &n, CAP, 0, UINT64_MAX) == 0 && usable(m, n) == 0);
    CHECK(ram_add(m, &n, CAP, UINT64_MAX - MB, 4 * MB, BOOT_MEM_RESERVED) == 0);
}

struct list { const struct boot_mem *m; uint32_t n; };

static bool nth(void *ctx, uint32_t i, struct boot_mem *out)
{
    const struct list *l = ctx;
    if (i >= l->n) return false;
    *out = l->m[i];
    return true;
}

static bool touches(const struct boot_mem *m, uint32_t n, uint64_t a, uint64_t b)    /* usable inside [a, b)? */
{
    for (uint32_t i = 0; i < n; i++)
        if (m[i].type == BOOT_MEM_USABLE && m[i].base < b && m[i].base + m[i].size > a) return true;
    return false;
}

/* A full table must never make reserved memory usable, whatever the order of the loader's entries */
static void build(void)
{
    static struct boot_mem in[302], m[CAP];
    uint32_t n = 0, c = 0;
    SECTION("reserved first, the usable range over it last, 300 entries in between");
    in[c++] = (struct boot_mem){ 40 * GB, 16 * MB, BOOT_MEM_RESERVED };
    in[c++] = (struct boot_mem){ 41 * GB, 4096, BOOT_MEM_ACPI_NVS };
    for (unsigned i = 0; i < 299; i++) in[c++] = (struct boot_mem){ 16 * MB + i * 4 * MB, 2 * MB, BOOT_MEM_USABLE };
    in[c++] = (struct boot_mem){ 32 * GB, 32 * GB, BOOT_MEM_USABLE };
    struct list l = { in, c };
    uint64_t lost = ram_build(m, &n, CAP, nth, &l);
    lost += ram_clean(m, &n, CAP);
    CHECK(n <= CAP && clean(m, n));
    CHECK(!touches(m, n, 40 * GB, 40 * GB + 16 * MB) && !touches(m, n, 41 * GB, 41 * GB + 4096));
    CHECK(touches(m, n, 32 * GB, 40 * GB) && touches(m, n, 41 * GB + 4096, 64 * GB));
    CHECK(usable(m, n) + lost == 32 * GB - 16 * MB - 4096 + 299 * 2 * MB);

    SECTION("excluded ranges that overlap each other and both ends");
    c = 0;
    in[c++] = (struct boot_mem){ 0, 20 * MB, BOOT_MEM_RESERVED };
    in[c++] = (struct boot_mem){ 16 * MB, 64 * MB, BOOT_MEM_USABLE };
    in[c++] = (struct boot_mem){ 30 * MB, 10 * MB, BOOT_MEM_ACPI };
    in[c++] = (struct boot_mem){ 35 * MB, 10 * MB, BOOT_MEM_RESERVED };
    in[c++] = (struct boot_mem){ 70 * MB, 64 * MB, BOOT_MEM_ACPI_NVS };
    l.n = c;
    CHECK(ram_build(m, &n, CAP, nth, &l) == 0 && ram_clean(m, &n, CAP) == 0);
    CHECK(usable(m, n) == 10 * MB + 25 * MB && !touches(m, n, 30 * MB, 45 * MB) && !touches(m, n, 70 * MB, 80 * MB));
}

int main(void)
{
    big_machine();
    many_pieces();
    build();
    return test_end("ramrange");
}
