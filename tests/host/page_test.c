/* The page pool (proc/page.c) on memory maps that no test machine has, up to 128 GB and more: make -C tests/host.
 * The maps are laid into one large reservation of address space; only the pool's bookkeeping and the few pages the
 * test writes to take real memory. */
#include "pagestub/kernel.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <time.h>
#include "test.h"

#define KB  (1ull << 10)
#define MB  (1ull << 20)
#define GB  (1ull << 30)
#define MAX_PIECES 256

static struct { uint64_t at, size; } map[MAX_PIECES];       /* offsets into the arena */
static unsigned nmap;
static uint8_t *arena;
static uint64_t arena_size;

int masked;
int posted, slept_ms;
void (*while_waiting)(void);
static unsigned logged_left_out;
void kprintf(const char *fmt, ...) { if (strstr(fmt, "left out")) logged_left_out++; }
void crash_save(uint32_t cause, uint64_t pc, uint64_t lr, uint64_t sp, uint64_t addr) {}
void fault_kernel(void) { printf("the pool stopped the kernel\n"); exit(1); }

bool platform_ram_pool(unsigned n, uintptr_t *base, uintptr_t *end)
{
    if (n >= nmap) return false;
    *base = (uintptr_t)arena + map[n].at;
    *end = *base + map[n].size;
    return true;
}

/* page.c clears the bookkeeping of a range (at its start) and every page it hands out. Only the first is done
 * here: clearing 128 GB of pages is not what is tested. */
extern uint8_t __sysimg_start[], __sysimg_end[];
static void *pool_memset(void *d, int c, size_t n)
{
    if ((uint8_t *)d == __sysimg_start) return memset(d, c, n);
    for (unsigned i = 0; i < nmap; i++)
        if ((uint8_t *)d == arena + ((map[i].at + 4095) & ~4095ull)) return memset(d, c, n);
    return d;
}

#define STR2(x) #x
#define STR(x) STR2(x)
#define SYM(x) STR(__USER_LABEL_PREFIX__) #x
/* the system image's place, which the linker script names in the kernel */
__asm__(".data\n.p2align 14\n.globl " SYM(__sysimg_start) "\n" SYM(__sysimg_start) ":\n.space 1048576\n"
        ".globl " SYM(__sysimg_end) "\n" SYM(__sysimg_end) ":\n.byte 0\n.text\n");

#undef memset
#define memset pool_memset
#include "../../proc/page.c"
#undef memset

static void reset(void)
{
    memset(range, 0, sizeof(range));
    nranges = 0;
    total = nfree = nidle = 0;
    head = NONE;
    evict = NULL;
    hand_range = 0;
    hand_page = 0;
    nmap = 0;
    logged_left_out = 0;
}

static void piece(uint64_t at, uint64_t size)
{
    map[nmap].at = at;
    map[nmap++].size = size;
}

/* The pages of a piece that can be handed out: whole ones, less the bookkeeping at its start */
static uint64_t pages_in(uint64_t at, uint64_t size)
{
    uint64_t from = (at + 4095) & ~4095ull, to = (at + size) & ~4095ull;
    if (to <= from) return 0;
    uint64_t all = (to - from) / 4096, cleared = (all * 2 + (all + 511) / 512 * 2 + 2 * ((all + 7) / 8) + 7) & ~7ull;
    uint64_t meta = (cleared + all * sizeof(void *) + 4095) / 4096;
    return all > meta ? all - meta : 0;
}

static bool in_map(const void *p)
{
    uint64_t off = (uint64_t)((const uint8_t *)p - arena);
    for (unsigned i = 0; i < nmap; i++)
        if (off >= map[i].at && off + 4096 <= map[i].at + map[i].size) return true;
    return false;
}

static double ms_since(const struct timespec *t0)
{
    struct timespec t1;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    return (t1.tv_sec - t0->tv_sec) * 1e3 + (t1.tv_nsec - t0->tv_nsec) / 1e6;
}

/* Every page once and no other, then runs, frees and the reserve */
static void use_all(uint64_t expect)
{
    uint32_t total_kb, free_kb;
    page_stats(&total_kb, &free_kb);
    CHECK(total_kb == expect * 4 && free_kb == expect * 4);

    uint8_t *seen = calloc(arena_size / 4096 / 8 + 1, 1);
    enum { EVERY = 4099, KEPT = 16384 };                /* pages kept to be freed again: a sample */
    static void *kept[KEPT];
    uint64_t got = 0, outside = 0, twice = 0;
    unsigned nkept = 0;
    for (void *p; (p = page_alloc(1)); got++) {
        uint64_t n = (uint64_t)((uint8_t *)p - arena) / 4096;
        if (!in_map(p) || ((uintptr_t)p & 4095)) outside++;
        else if (seen[n / 8] & (1 << (n % 8))) twice++;
        else seen[n / 8] |= (uint8_t)(1 << (n % 8));
        if (got % EVERY == 0 && nkept < KEPT) kept[nkept++] = p;
    }
    CHECK(got == expect);
    CHECK(!outside && !twice);
    CHECK(!page_spare());
    CHECK(!page_alloc(1) && !page_alloc(4) && masked == 0);

    for (unsigned i = 0; i < nkept; i++) page_free(kept[i]);
    page_stats(&total_kb, &free_kb);
    CHECK(free_kb == nkept * 4);
    CHECK(page_spare() == (nkept * 4 > PROC_RESERVE_KB));
    unsigned again = 0;
    for (void *p; (p = page_alloc(1)); again++) CHECK(page_is_pool(p));
    CHECK(again == nkept);
    free(seen);
}

static void runs(void)
{
    uint32_t total_kb, free_kb, before;
    page_stats(&total_kb, &before);
    uint8_t *a = page_alloc(4), *b = page_alloc(2000), *c = page_alloc(4);
    CHECK(a && b && c);
    CHECK(in_map(a) && in_map(a + 3 * 4096) && in_map(b) && in_map(b + 1999 * 4096) && in_map(c));
    CHECK(b >= a + 4 * 4096 || b + 2000 * 4096 <= a);
    CHECK(c >= b + 2000 * 4096 || c + 4 * 4096 <= b);
    for (unsigned i = 0; i < 2000; i += 499) CHECK(page_refs(b + i * 4096) == 1);
    page_free_n(b, 2000);
    page_stats(&total_kb, &free_kb);
    CHECK(free_kb == before - 8 * 4);
    page_free_n(a, 4);
    page_free_n(c, 4);
    page_stats(&total_kb, &free_kb);
    CHECK(free_kb == before && masked == 0);
}

/* A pool that is full but for one stretch: the run is found there, and only as long as the stretch */
static void runs_when_full(void)
{
    enum { N = 3000 };
    uint8_t *mine = page_alloc(N);
    CHECK(mine);
    while (page_alloc(512)) {}
    while (page_alloc(1)) {}
    page_free_n(mine, N);
    CHECK(!page_alloc(N + 1));
    uint8_t *a = page_alloc(2000);
    CHECK(a == mine);
    CHECK(!page_alloc(1001));
    uint8_t *b = page_alloc(1000);
    CHECK(b == mine + 2000 * 4096);
    CHECK(!page_alloc(1));
    page_free(mine + 100 * 4096);
    page_free(mine + 102 * 4096);
    CHECK(!page_alloc(2));
    page_free(mine + 101 * 4096);
    CHECK(page_alloc(3) == mine + 100 * 4096 && masked == 0);
}

static uint8_t *held;                       /* HELD pages in a row that the stand-in cache holds */
enum { HELD = 4000 };
static void *slot[HELD];

static void give_up(void **s)
{
    page_uncache(*s);
    page_free(*s);
    *s = NULL;
}

static void hold(void)
{
    held = page_alloc(HELD);
    CHECK(held);
    page_set_reclaim(give_up);
    for (unsigned i = 0; i < HELD; i++) {
        slot[i] = held + i * 4096ull;
        page_set_cache(slot[i], &slot[i]);
    }
    while (nfree) CHECK(page_alloc(1));                     /* all but the cache's pages is in use */
}

/* A pool that is full but for what a cache holds: a run is made of the cache's pages, and only of those needed */
static void runs_from_cache(void)
{
    hold();
    uint8_t *a = page_alloc(1000);
    CHECK(a >= held && a + 1000 * 4096ull <= held + HELD * 4096ull);
    uint32_t total_kb, free_kb;
    page_stats(&total_kb, &free_kb);
    CHECK(page_cached_kb() == (HELD - 1000) * 4u && free_kb >= page_cached_kb() && masked == 0);
    /* single pages: every cached page is given up before an allocation fails */
    unsigned got = 0;
    while (page_alloc(1)) got++;
    CHECK(got == HELD - 1000 && !page_cached_kb() && masked == 0);
}

/* A page that was used since the hand passed it stays one round longer than its neighbours */
static void used_stays(void)
{
    hold();
    CHECK(page_alloc(1));                                   /* the first round ends the marks of new pages */
    unsigned kept = 0;
    while (kept < HELD && !slot[kept]) kept++;
    page_used(slot[kept]);
    for (unsigned i = 0; i < 100; i++) CHECK(page_alloc(1));
    CHECK(slot[kept] && masked == 0);
}

static void reserve_grows(void)
{
    /* the RAM of the machine and the bounds of its reserve in kB: a 128th of the pool, 4 MB to 64 MB */
    static const struct { uint64_t mb; uint32_t from, to; } at[] = {
        { 96, 4096, 4096 }, { 2048, 16000, 16384 }, { 8192, 62000, 65536 }, { 32768, 65536, 65536 } };
    for (unsigned i = 0; i < sizeof(at) / sizeof(at[0]); i++) {
        reset();
        piece(1 * MB, at[i].mb * MB);
        page_init();
        CHECK(page_reserve_kb() >= at[i].from && page_reserve_kb() <= at[i].to);
    }
}

static void machine(const char *name, void (*lay)(void), bool exhaust)
{
    SECTION(name);
    uint64_t expect = 0;
    reset();
    lay();
    for (unsigned i = 0; i < nmap; i++) expect += pages_in(map[i].at, map[i].size);
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    page_init();
    printf("    %llu pages, set up in %.1f ms\n", (unsigned long long)expect, ms_since(&t0));
    runs();
    if (exhaust) use_all(expect);
}

static void two_gb(void) { piece(1 * MB, 2 * GB - 1 * MB); }

/* a PC: holes, borders that are no page borders, a tiny range that holds nothing, one split at 4 GB */
static void gaps_32gb(void)
{
    piece(1 * MB, 1800 * MB);
    piece(1900 * MB + 123, 4096);                       /* no whole page */
    piece(1910 * MB + 512, 8192);                       /* one page, taken by its bookkeeping */
    piece(2048 * MB + 100, 1024 * MB - 200);
    piece(3584 * MB, 512 * MB - 1 * MB);
    piece(4 * GB - 1 * MB, 1 * MB);                     /* the two halves of a range that crosses 4 GB */
    piece(4 * GB, 29 * GB);
}
static void sixty_four_gb(void) { piece(1 * MB, 3 * GB); piece(4 * GB, 61 * GB); }
static void one_hundred_twenty_eight_gb(void) { piece(1 * MB, 2 * GB); piece(4 * GB, 62 * GB); piece(67 * GB, 64 * GB); }

/* more ranges than the pool has places for: the large ones are taken, and what is not is said */
static void many_ranges(void)
{
    for (unsigned i = 0; i < 200; i++) piece(i * 8 * MB, (1 + i % 4) * MB);
    piece(2 * GB, 1 * GB);
    piece(4 * GB, 2 * GB);
}

static void left_out(void)
{
    uint32_t total_kb, free_kb;
    page_stats(&total_kb, &free_kb);
    uint64_t large = pages_in(map[200].at, map[200].size) + pages_in(map[201].at, map[201].size), small = 0;
    /* the 60 other places: 50 pieces of 4 MB and 10 of 3 MB */
    small = 50 * pages_in(0, 4 * MB) + 10 * pages_in(0, 3 * MB);
    CHECK(total_kb == (large + small) * 4);
    CHECK(logged_left_out == 1);
}

/* page_low_wait(): an allocation that leaves little free wakes the waiter once, and only while it waits */
static void take_all_but(void)
{
    static void *held[1 << 16];
    unsigned n = 0;
    uint32_t total_kb, free_kb;
    for (page_stats(&total_kb, &free_kb); free_kb > 8192 && n < 1u << 16; page_stats(&total_kb, &free_kb))
        held[n++] = page_alloc(64);
    while (n) page_free_n(held[--n], 64);
}

static void low_memory(void)
{
    posted = slept_ms = 0;
    take_all_but();
    CHECK(!posted);                             /* nobody waits */
    while_waiting = take_all_but;
    page_low_wait(false, 5000);
    CHECK(!posted && slept_ms == 5000);                 /* sleeps the whole time, and does not watch */
    page_low_wait(true, 5000);
    CHECK(posted == 1);                         /* once, however many allocations follow */
    while_waiting = NULL;
    CHECK(!masked);
}

int main(void)
{
    arena_size = 320 * GB;
    arena = mmap(NULL, arena_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (arena == MAP_FAILED) { printf("page_test: no address space for the maps\n"); return 1; }

    machine("2 GB in one range", two_gb, true);
    machine("32 GB with holes", gaps_32gb, true);
    machine("64 GB", sixty_four_gb, true);
    machine("128 GB", one_hundred_twenty_eight_gb, true);
    machine("202 ranges", many_ranges, false);
    left_out();
    use_all((uint64_t)total);

    SECTION("full pool, 2 GB");
    reset();
    two_gb();
    page_init();
    runs_when_full();

    SECTION("full pool, a cache's pages make room for a run");
    reset();
    two_gb();
    page_init();
    runs_from_cache();

    SECTION("a cache's page that was used stays longer");
    reset();
    two_gb();
    page_init();
    used_stays();

    SECTION("memory runs short: who waits for it is woken");
    reset();
    piece(0, 128 * MB);
    page_init();
    low_memory();

    SECTION("one range of 300 GB: more than one part of a page number");
    reset();
    piece(0, 300 * GB);
    page_init();
    uint32_t total_kb, free_kb;
    page_stats(&total_kb, &free_kb);
    CHECK(nranges == 2 && total_kb > 299 * (GB / KB) && total_kb < 300 * (GB / KB));
    runs();

    SECTION("the reserve of the user's programs grows with the pool");
    reserve_grows();

    SECTION("references, a cache's pages, the system image");
    reset();
    piece(1 * MB, 64 * MB);
    page_init();
    uint8_t *p = page_alloc(1);
    CHECK(page_ref(p) && page_refs(p) == 2);
    page_free(p);
    static void *cached_at;
    cached_at = p;
    page_set_cache(p, &cached_at);
    page_stats(&total_kb, &free_kb);
    CHECK(free_kb == total_kb);                         /* only the cache holds it */
    page_uncache(p);
    page_free(p);
    CHECK(page_refs(p) == 0 && !page_ref(p) && !page_is_pool(arena) && !page_is_pool(NULL));
    uint32_t without = total_kb;
    CHECK(!page_pool_add(__sysimg_start, __sysimg_end - 4096));     /* only the whole image */
    CHECK(page_pool_add(__sysimg_start, __sysimg_end));
    page_stats(&total_kb, &free_kb);
    CHECK(total_kb > without && free_kb == total_kb && page_is_pool(__sysimg_end - 1));
    CHECK(!page_pool_add(__sysimg_start, __sysimg_end));            /* once */

    reset();
    return test_end("page_test");
}
