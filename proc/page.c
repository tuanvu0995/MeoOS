/* Page pool: all the RAM the platform leaves for it (platform_ram_pool()), in 4 KB pages, one reference count per
 * page. Pages are named by the kernel's own (virtual) address of them; only the architecture's page-table code
 * turns such a pointer into a physical address. A count of 0 means free.
 *
 * The RAM comes in up to RANGES ranges (holes between them cost nothing), each with its bookkeeping at its start:
 * 2 bytes and 2 bits per page, a count of free pages per block of 2 MB, and a pointer per page for the cache. A page number is the range and the
 * page's place in it.
 *
 * One page is taken and given back in constant time: pages that were used and are free again form one list whose
 * links are stored in the pages themselves, and the pages of a range from `untouched` upwards have never been used
 * and are in no list (boot does not have to write to every page). Several contiguous pages (window surfaces,
 * kernel stacks, the file system's cache) are found by searching the counts, skipping blocks that are full. The
 * search drops the lock after every block.
 *
 * No driver needs pool pages below 4 GB: a device is given 64-bit addresses, or memory from dma_alloc() with
 * DMA_BELOW_4G (the kernel heap). So the highest range is used first.
 *
 * A page that a cache holds (the page cache of files) has a mark, and the place where the cache keeps the pointer to
 * it. While the cache's reference is its only one it is counted in `nidle`: free as far as anybody asking is
 * concerned. When the pool runs short it has the cache give such pages up (the cache's evict function). Which ones:
 * a hand goes round all pages, block by block, and passes over a page once if it was used since its last visit. No
 * walk over the cache's own structures, and the lock is dropped after every block. */
#include "kernel.h"
#include "reliab.h"
#include "page.h"

#define RANGES      62                      /* ranges of RAM (the page number has room for 64); of more, the
                                               largest are kept */
#define RANGE_SHIFT 26                      /* page number: range << RANGE_SHIFT | page in it (256 GB a range) */
#define BLOCK       512u                    /* pages in a block of 2 MB */
#define NONE        UINT32_MAX
#define RECLAIM_BATCH 64u                   /* pages given back at least when the pool asks */

struct range {
    uint8_t  *base;                         /* the first page handed out; the bookkeeping lies before it */
    uint32_t  npages;
    uint32_t  untouched;                    /* from here on never used: free, and in no list */
    uint32_t  hint;                         /* where the last contiguous run ended; never above untouched */
    uint16_t *refs;                         /* one count per page */
    uint16_t *spare;                        /* free pages in each block */
    uint8_t  *cached;                       /* one bit per page: a cache holds it */
    uint8_t  *recent;                       /* one bit per page: used since the hand passed it */
    void   ***owner;                        /* of a cached page: the cache's pointer to it */
};
static struct range range[RANGES + 1];      /* one more for page_pool_add() */
static unsigned nranges;
static uint32_t total, nfree;               /* pages */
static uint32_t nidle;                      /* marked pages whose one user is the cache */
static uint32_t noverhead;                  /* pages a cache keeps its own pointers in (page_cache_overhead) */
static void (*evict)(void **slot);
static unsigned hand_range;                 /* where reclaim() goes on */
static uint32_t hand_page;
extern uint8_t __sysimg_start[] __attribute__((weak)), __sysimg_end[] __attribute__((weak));
/* page_low_wait(): one task waits; the flag is up until it has been woken once */
static sem_t low_wake;
static volatile bool low_watched;
static uint32_t low_kb;
#define DIRTY_MAX_KB 65536u                 /* as the file cache limits it: a 16th of the pool, at most this */

static struct range *range_of(uint32_t i) { return &range[i >> RANGE_SHIFT]; }
static uint32_t in_range(uint32_t i) { return i & ((1u << RANGE_SHIFT) - 1); }
static uint16_t *ref_of(uint32_t i) { return &range_of(i)->refs[in_range(i)]; }
static uint8_t *page_at(uint32_t i) { return range_of(i)->base + (size_t)in_range(i) * PAGE_SIZE; }
/* The number of the pool page at p, or NONE */
static uint32_t index_of(const void *p)
{
    for (unsigned r = 0; r < nranges; r++) {
        uintptr_t k = ((uintptr_t)p - (uintptr_t)range[r].base) / PAGE_SIZE;    /* below base: a huge number */
        if (k < range[r].npages) return r << RANGE_SHIFT | (uint32_t)k;
    }
    return NONE;
}
/* At the start of a free page that is in the list. A free page is memory that nobody may write to, so what is
 * read back from one is checked before it is followed: `check` ties the two links to the page. */
struct link { uint32_t prev, next, check; };
static uint32_t head = NONE;

static struct link *link_of(uint32_t i) { return (struct link *)page_at(i); }
static uint32_t check_of(uint32_t i, uint32_t prev, uint32_t next) { return 0x50414745u ^ i ^ (prev << 11 | prev >> 21) ^ ~next; }

/* A page number the list may hold: inside the used part of a range (so its address is inside the pool and page
 * aligned), and free */
static bool listed(uint32_t i) { return (i >> RANGE_SHIFT) < nranges && in_range(i) < range_of(i)->untouched && !*ref_of(i); }

/* Something wrote into a free page: the allocator cannot be trusted any more, and carrying on would give pages
 * away twice. Stop here, where it is noticed. */
static void damaged(uint32_t i) __attribute__((noreturn));
static void damaged(uint32_t i)
{
    kprintf("[page] free list damaged at page %p: something wrote to it after it was freed\n",
            (void *)page_at(i));
    crash_save(0, (uintptr_t)__builtin_return_address(0), 0, 0, (uintptr_t)page_at(i));
    fault_kernel();
}

/* The links of listed page i, checked */
static struct link read_link(uint32_t i)
{
    if (!listed(i)) damaged(i);
    struct link l = *link_of(i);
    if (l.check != check_of(i, l.prev, l.next) || (l.prev != NONE && !listed(l.prev)) || (l.next != NONE && !listed(l.next)))
        damaged(i);
    return l;
}

static void write_link(uint32_t i, uint32_t prev, uint32_t next) { *link_of(i) = (struct link){ prev, next, check_of(i, prev, next) }; }

/* All of these with interrupts masked */
static void push(uint32_t i)
{
    write_link(i, NONE, head);
    if (head != NONE) write_link(head, i, read_link(head).next);
    head = i;
}

static void unlink_page(uint32_t i)
{
    struct link l = read_link(i);
    if (l.prev != NONE) write_link(l.prev, read_link(l.prev).prev, l.next);
    else head = l.next;
    if (l.next != NONE) write_link(l.next, l.prev, read_link(l.next).next);
}

/* A free page that is in no list any more gets its first user */
static void use(uint32_t i)
{
    *ref_of(i) = 1;
    range_of(i)->spare[in_range(i) / BLOCK]--;
    nfree--;
}

static uint32_t take_one(void)
{
    uint32_t i = head;
    if (i != NONE) unlink_page(i);              /* the page freed last: likely still in the cache */
    else
        for (unsigned r = nranges; r-- && i == NONE; )
            if (range[r].untouched < range[r].npages) i = r << RANGE_SHIFT | range[r].untouched++;
    if (i != NONE) use(i);
    return i;
}

/* n free pages in a row in range r, at `from` (at most `untouched`) or later: takes them and returns the place of
 * the first one in the range, or NONE. The lock is dropped after every block, so what was counted is looked at
 * again before it is taken. */
static uint32_t run_in(unsigned r, uint32_t from, uint32_t n)
{
    struct range *g = &range[r];
    uint32_t start = from, k = from, found = NONE;      /* [start, k) was free when it was looked at */
    while (found == NONE && start + n <= g->npages) {
        irq_state_t f = arch_irq_save();
        uint32_t used = g->untouched;
        if (k < used) {
            uint32_t end = (k | (BLOCK - 1)) + 1, spare = g->spare[k / BLOCK];
            if (end > used) end = used;
            if (!spare) start = k = end;
            else if (spare == BLOCK) k = end;
            else
                for (; k < end && k - start < n; k++)
                    if (g->refs[k]) start = k + 1;
        }
        if ((k - start >= n || k >= used) && start + n <= g->npages) {     /* behind `used` all is free */
            uint32_t busy = start + n;
            while (busy > start && !g->refs[busy - 1]) busy--;
            if (busy != start) start = k = busy;                            /* taken meanwhile */
            else {
                for (uint32_t j = start; j < start + n; j++) {
                    if (j < g->untouched) unlink_page(r << RANGE_SHIFT | j);
                    use(r << RANGE_SHIFT | j);
                }
                if (start + n > g->untouched) g->untouched = start + n;
                g->hint = start + n;
                found = start;
            }
        }
        arch_irq_restore(f);
    }
    return found;
}

static uint32_t take_run(uint32_t n)
{
    if (nfree < n) return NONE;
    for (int again = 0; again < 2; again++)     /* from where the last run ended, then from the start */
        for (unsigned r = nranges; r--; ) {
            uint32_t k = run_in(r, again ? 0 : range[r].hint, n);
            if (k != NONE) return r << RANGE_SHIFT | k;
        }
    return NONE;
}

/* [start, end), at most 256 GB, becomes one more range; false: too small to hold a page besides its bookkeeping,
 * or no place left in the table */
static bool add_piece(uintptr_t start, uintptr_t end)
{
    start = (uintptr_t)PAGE_ALIGN(start);                   /* a page table in an unaligned page is no table */
    end &= ~(uintptr_t)(PAGE_SIZE - 1);
    if (end <= start) return false;
    size_t all = (end - start) / PAGE_SIZE;
    size_t blocks = (all + BLOCK - 1) / BLOCK;
    size_t bits = (all + 7) / 8;
    size_t cleared = (((all + blocks) * sizeof(uint16_t) + 2 * bits) + sizeof(void *) - 1) & ~(sizeof(void *) - 1);
    size_t meta = (size_t)(PAGE_ALIGN((uint64_t)cleared + all * sizeof(void *)) / PAGE_SIZE);
    if (all <= meta || nranges == RANGES + 1) return false;
    struct range *g = &range[nranges];
    memset((void *)start, 0, cleared);                      /* owner[] is read only for a marked page */
    g->refs = (uint16_t *)start;
    g->spare = g->refs + all;
    g->cached = (uint8_t *)(g->spare + blocks);
    g->recent = g->cached + bits;
    g->owner = (void ***)(start + cleared);
    g->base = (uint8_t *)start + meta * PAGE_SIZE;
    g->npages = (uint32_t)(all - meta);
    for (uint32_t k = 0; k < g->npages; k += BLOCK)
        g->spare[k / BLOCK] = (uint16_t)(g->npages - k < BLOCK ? g->npages - k : BLOCK);
    irq_state_t f = arch_irq_save();
    nranges++;                                              /* complete before anybody sees it */
    total += g->npages;
    nfree += g->npages;
    arch_irq_restore(f);
    return true;
}

/* A range of RAM of any size; false: none of it was taken */
static bool add_range(uintptr_t start, uintptr_t end)
{
    const uint64_t most = (uint64_t)PAGE_SIZE << RANGE_SHIFT;
    bool added = false;
    while (end > start && end - start > most) {
        added |= add_piece(start, start + (uintptr_t)most);
        start += (uintptr_t)most;
    }
    return add_piece(start, end) || added;
}

void page_init(void)
{
    static struct { uintptr_t start, end; } keep[RANGES];   /* the largest ones */
    __typeof__(keep[0]) r;
    unsigned n = 0, dropped = 0;
    uint64_t lost = 0;
    for (unsigned i = 0; platform_ram_pool(i, &r.start, &r.end); i++) {
        if (n < RANGES) { keep[n++] = r; continue; }
        unsigned least = 0;
        for (unsigned k = 1; k < RANGES; k++)
            if (keep[k].end - keep[k].start < keep[least].end - keep[least].start) least = k;
        dropped++;
        if (r.end - r.start > keep[least].end - keep[least].start) {
            lost += keep[least].end - keep[least].start;
            keep[least] = r;
        } else
            lost += r.end - r.start;
    }
    for (unsigned k = 0; k < n; k++) add_range(keep[k].start, keep[k].end);
    if (dropped) kprintf("[page] %u small ranges of RAM left out of the pool, %u KB\n", dropped, (unsigned)(lost / 1024));
}

#ifdef C3_TESTS
/* For "proctest pagedamage": what a write through a stale pointer does to the list. Stops the kernel. */
void page_test_damage(void)
{
    void *a = page_alloc(1), *b = page_alloc(1);
    page_free(a);
    page_free(b);                       /* b heads the list */
    memset(b, 0x5a, 16);                /* the write that must not happen */
    page_alloc(1);
}
#endif

int page_is_pool(const void *p) { return index_of(p) != NONE; }

static bool is_cached(uint32_t i) { return range_of(i)->cached[in_range(i) / 8] & (1u << (in_range(i) % 8)); }

bool page_pool_add(void *start, void *end)
{
    static bool added;
    if (added || !nranges || start != __sysimg_start || end != __sysimg_end) return false;
    added = add_range((uintptr_t)start, (uintptr_t)end);
    return added;
}

void page_set_reclaim(void (*fn)(void **slot)) { evict = fn; }

uint32_t page_cached_kb(void) { return (nidle + noverhead) * (PAGE_SIZE / 1024); }

void page_cache_overhead(int pages)
{
    irq_state_t f = arch_irq_save();
    noverhead += (uint32_t)pages;
    arch_irq_restore(f);
}

/* Page i is the cache's alone: with interrupts masked */
static bool idle(uint32_t i) { return is_cached(i) && *ref_of(i) == 1; }

/* Have the cache give up about `want` pages (at least RECLAIM_BATCH) that nobody else holds, and say how many it did.
 * A block at a time, so no core waits for more than a block's worth. No sleep, no disk. */
static unsigned reclaim(uint64_t want)
{
    if (!evict) return 0;
    if (want < RECLAIM_BATCH) want = RECLAIM_BATCH;
    unsigned freed = 0;
    /* twice round: what the first visit passes over as used goes on the second */
    for (uint64_t left = 2 * (uint64_t)(total / BLOCK + nranges) + 1; left && freed < want && nidle; left--) {
        irq_state_t f = arch_irq_save();
        unsigned r = hand_range;
        struct range *g = &range[r];
        uint32_t k = hand_page, end = (k | (BLOCK - 1)) + 1;
        if (end > g->npages) end = g->npages;
        for (; k < end && freed < want; k++) {
            if (!(k & 7) && !g->cached[k / 8]) { k += 7; continue; }
            if (!idle(r << RANGE_SHIFT | k)) continue;
            if (g->recent[k / 8] & (1u << (k % 8))) g->recent[k / 8] &= (uint8_t)~(1u << (k % 8));
            else { evict(g->owner[k]); freed++; }
        }
        if (k >= g->npages) { hand_range = (r + 1) % nranges; k = 0; }
        hand_page = k;
        arch_irq_restore(f);
    }
    return freed;
}

/* Make n neighbours free by having the cache give up only the pages among them; false: there are no n neighbours
 * that are free or the cache's alone. The lock is dropped after every block; a page taken meanwhile is left, and the
 * search that follows sees it. */
static bool clear_run(uint32_t n)
{
    for (unsigned r = nranges; r--; ) {
        const struct range *g = &range[r];
        uint32_t run = 0;
        for (uint32_t k = 0; k < g->npages; ) {
            irq_state_t f = arch_irq_save();
            uint32_t end = (k | (BLOCK - 1)) + 1;
            if (end > g->npages) end = g->npages;
            if (g->spare[k / BLOCK] == BLOCK) run += end - k, k = end;
            else
                for (; k < end && run < n; k++)
                    run = !g->refs[k] || idle(r << RANGE_SHIFT | k) ? run + 1 : 0;
            arch_irq_restore(f);
            if (run < n) continue;
            for (uint32_t j = k - run, last = j + n; j < last; ) {
                f = arch_irq_save();
                for (uint32_t stop = (j | (BLOCK - 1)) + 1; j < last && j < stop; j++)
                    if (idle(r << RANGE_SHIFT | j)) evict(g->owner[j]);
                arch_irq_restore(f);
            }
            return true;
        }
    }
    return false;
}

static void *zeroed(uint32_t first, unsigned n);

void *page_try_alloc(unsigned n)
{
    if (!n || n > total) return NULL;
    uint32_t first;
    if (n == 1) {
        irq_state_t f = arch_irq_save();
        first = take_one();
        arch_irq_restore(f);
    } else {
        first = take_run(n);                    /* masks interrupts itself, as for page_alloc() */
    }
    return zeroed(first, n);
}

/* Only wakes: with interrupts masked, so that the caller is not switched away from here */
static void low_check(void)
{
    irq_state_t f = arch_irq_save();
    if (low_watched && !page_above(low_kb)) {
        low_watched = false;
        sem_post(&low_wake);
    }
    arch_irq_restore(f);
}

void page_low_wait(bool watch, uint32_t ms)
{
    /* first a pause: while memory stays short, the waiter runs ten times a second, not at every allocation */
    uint32_t pause = ms < PAGE_LOW_PAUSE_MS ? ms : PAGE_LOW_PAUSE_MS;
    if (!watch) {                           /* one sleep, one wake: the idle system pays nothing for the watch */
        task_sleep(ms);
        return;
    }
    task_sleep(pause);
    uint32_t dirty_kb = total / 16 * (PAGE_SIZE / 1024);
    low_kb = page_reserve_kb() + (dirty_kb < DIRTY_MAX_KB ? dirty_kb : DIRTY_MAX_KB);
    low_watched = true;
    low_check();
    if (ms > pause) sem_wait_timeout(&low_wake, ms - pause);
    low_watched = false;
}

void *page_alloc(unsigned n)
{
    if (!n || n > total) return NULL;
    uint32_t first = NONE;
    if (nidle && nfree < n) reclaim(n - nfree);
    if (n == 1) {
        do {
            irq_state_t f = arch_irq_save();
            first = take_one();
            arch_irq_restore(f);
            /* another core may take what was just freed, or evict the last idle page itself and leave it free. Each
             * turn gives a page up or finds one free, so it ends */
        } while (first == NONE && ((nidle && reclaim(1)) || nfree));
    } else {
        first = take_run(n);
        /* a run needs neighbours, which the pages given back first may not be: the cache gives up those of one run,
         * and if that does not do it, everything idle goes */
        if (first == NONE && evict && nidle) {
            if (clear_run(n)) first = take_run(n);
            if (first == NONE && reclaim(total)) first = take_run(n);
        }
    }
    if (low_watched) low_check();
    return zeroed(first, n);
}

static void *zeroed(uint32_t first, unsigned n)
{
    if (first == NONE) return NULL;
    void *ret = page_at(first);
    memset(ret, 0, (size_t)n * PAGE_SIZE);
    return ret;
}

void page_set_cache(void *p, void **slot)
{
    uint32_t i = index_of(p);
    struct range *g = range_of(i);
    uint32_t k = in_range(i);
    irq_state_t f = arch_irq_save();
    g->owner[k] = slot;
    g->cached[k / 8] |= (uint8_t)(1u << (k % 8));
    g->recent[k / 8] |= (uint8_t)(1u << (k % 8));
    if (*ref_of(i) == 1) nidle++;
    arch_irq_restore(f);
}

void page_used(void *p)
{
    uint32_t i = index_of(p);
    irq_state_t f = arch_irq_save();
    range_of(i)->recent[in_range(i) / 8] |= (uint8_t)(1u << (in_range(i) % 8));
    arch_irq_restore(f);
}

void page_uncache(void *p)
{
    uint32_t i = index_of(p);
    irq_state_t f = arch_irq_save();
    if (is_cached(i) && *ref_of(i) == 1) nidle--;
    range_of(i)->cached[in_range(i) / 8] &= (uint8_t)~(1u << (in_range(i) % 8));
    arch_irq_restore(f);
}

/* A reference can only be added to a page that is in use: a caller that got false must not map or free it */
bool page_ref(void *p)
{
    uint32_t i = index_of(p);
    if (i == NONE) return false;
    uint16_t *refs = ref_of(i);
    irq_state_t f = arch_irq_save();
    bool ok = *refs && *refs < UINT16_MAX;
    if (ok && (*refs)++ == 1 && is_cached(i)) nidle--;
    arch_irq_restore(f);
    return ok;
}

unsigned page_refs(const void *p)
{
    uint32_t i = index_of(p);
    if (i == NONE) return 0;
    irq_state_t f = arch_irq_save();
    unsigned n = *ref_of(i);
    arch_irq_restore(f);
    return n;
}

void page_free(void *p)
{
    uint32_t i = index_of(p);
    if (i == NONE) return;
    uint16_t *refs = ref_of(i);
    irq_state_t f = arch_irq_save();
    if (!*refs) kprintf("[page] free of a free page %p\n", p);
    else if (--*refs == 0) {
        nfree++;
        range_of(i)->spare[in_range(i) / BLOCK]++;
        push(i);
    } else if (*refs == 1 && is_cached(i)) nidle++;
    arch_irq_restore(f);
}

void page_free_n(void *p, unsigned n)
{
    for (unsigned i = 0; i < n; i++) page_free((uint8_t *)p + (size_t)i * PAGE_SIZE);
}

bool page_above(uint32_t kb) { return (uint64_t)(nfree + nidle) * (PAGE_SIZE / 1024) > kb; }

bool page_spare(void) { return page_above(PROC_RESERVE_KB); }

uint32_t page_reserve_kb(void)
{
    uint64_t kb = (uint64_t)total * (PAGE_SIZE / 1024) / 128;
    return kb < PROC_RESERVE_KB ? PROC_RESERVE_KB : kb > PROC_RESERVE_MAX_KB ? PROC_RESERVE_MAX_KB : (uint32_t)kb;
}

void page_stats(uint32_t *total_kb, uint32_t *free_kb)
{
    *total_kb = total * (PAGE_SIZE / 1024);
    *free_kb = (nfree + nidle + noverhead) * (PAGE_SIZE / 1024);
}
