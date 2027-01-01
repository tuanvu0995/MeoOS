/* Per-process page tables for AArch64 (4 KB granule, 39-bit addresses, three levels).
 *
 * Every address space shares the kernel's first-level entries below 4 GB (1-4 GB RAM, identity mapped, privileged
 * access only, global; the entry for 0-1 GB is empty in the kernel's table and each process's own: the low window).
 * User pages sit there and at 4 GB and above, are tagged with the process's
 * ASID (non-global), never executable for the kernel (PXN) and executable for the user only when MM_X. */
#include "kernel.h"
#include "mm.h"

extern uint64_t l1_table[512];          /* the kernel's own table (start.S) */
#define KERNEL_L1 ((unsigned)(USER_BASE >> 30))     /* first-level entries below USER_BASE: the kernel's, shared */

#define PTE_VALID   1ull
#define PTE_TABLE   3ull
#define PTE_PAGE    3ull
#define PTE_ATTR0   (0ull << 2)         /* device memory: MAIR attribute 0 (start.S) */
#define PTE_ATTR1   (1ull << 2)         /* normal memory */
#define PTE_ATTR2   (2ull << 2)         /* normal memory, not cached: writes combine */
#define PTE_ATTRS   (7ull << 2)
#define PTE_USER    (1ull << 6)         /* AP[1]: EL0 may access */
#define PTE_RO      (1ull << 7)         /* AP[2]: read-only */
#define PTE_SH      (3ull << 8)
#define PTE_AF      (1ull << 10)
#define PTE_NG      (1ull << 11)
#define PTE_PXN     (1ull << 53)
#define PTE_UXN     (1ull << 54)
#define PTE_SW_KEEP (1ull << 55)        /* software bit: page does not come from the pool */
#define PTE_SW_X    (1ull << 56)        /* software bit: remembered MM_X */
#define PTE_SW_SHARED (1ull << 57)      /* software bit: a page of a shared object */
#define PTE_SW_COW  (1ull << 58)        /* software bit: a private page shared since a fork, read-only until copied */
#define PTE_NOT_PRIVATE (PTE_SW_KEEP | PTE_SW_SHARED)
#define PTE_ADDR    0x0000fffffffff000ull

static inline unsigned idx(uint64_t va, int level) { return (unsigned)(va >> (30 - 9 * level)) & 511; }

/* TLB flushes use the broadcast ("is") forms: they reach every core, and the dsb waits until all have
 * done it. A process leaves entries tagged with its ASID in the TLB of every core it ever ran on, so a
 * flush on the calling core alone would let another core go on using a translation that is gone, also
 * for a process with a single thread.
 * Order: the table entry is written, "dsb ishst" makes that write visible to the table walkers of every
 * core, then the invalidation, "dsb ish" waits for it everywhere, "isb". Without the first barrier a core
 * could walk the old entry once more after its TLB was flushed and keep it. */
static inline void tlb_flush_page(const struct mm *mm, uint64_t va)
{
    uint64_t arg = ((uint64_t)mm->asid << 48) | (va >> 12);
    __asm__ volatile("dsb ishst\n\ttlbi vale1is, %0\n\tdsb ish\n\tisb" : : "r"(arg) : "memory");
}

static inline void tlb_flush_asid(const struct mm *mm)
{
    uint64_t arg = (uint64_t)mm->asid << 48;
    __asm__ volatile("dsb ishst\n\ttlbi aside1is, %0\n\tdsb ish\n\tisb" : : "r"(arg) : "memory");
}

/* After writing new valid entries (nothing to invalidate: a missing translation is never cached): the
 * writes must have reached the table walkers before this or another core uses the mapping. */
static inline void pte_sync(void)
{
    __asm__ volatile("dsb ishst\n\tisb" : : : "memory");
}

static uint64_t *walk(const struct mm *mm, uint64_t va, bool create, struct mm *owner)
{
    if (!user_addr(va)) return NULL;
    uint64_t *t = mm->l1;
    for (int level = 0; level < 2; level++) {
        uint64_t *e = &t[idx(va, level)];
        if (!(*e & PTE_VALID)) {
            if (!create) return NULL;
            task_nokill_enter();            /* the new table is nobody's until it is linked */
            void *n = page_alloc(1);
            if (!n) { task_nokill_leave(); return NULL; }
            owner->tables++;
            /* page_alloc() has cleared the page: no core's table walker may see the link before the zeros */
            __asm__ volatile("dsb ishst" : : : "memory");
            *e = virt_to_phys(n) | PTE_TABLE;
            task_nokill_leave();
        }
        t = (uint64_t *)phys_to_virt(*e & PTE_ADDR);
    }
    return &t[idx(va, 2)];
}

/* The entry of the first mapped page at or above *va and below end, with *va moved there; NULL: none */
static uint64_t *next_mapped(const struct mm *mm, uint64_t *va, uint64_t end)
{
    while (*va < end) {
        uint64_t *t = mm->l1;
        int level;
        for (level = 0; level < 2 && (t[idx(*va, level)] & PTE_VALID); level++)
            t = (uint64_t *)phys_to_virt(t[idx(*va, level)] & PTE_ADDR);
        if (level < 2) {                                /* no table: all it would cover is unmapped */
            *va = (*va | ((1ull << (30 - 9 * level)) - 1)) + 1;
            continue;
        }
        if (t[idx(*va, 2)] & PTE_VALID) return &t[idx(*va, 2)];
        *va += PAGE_SIZE;
    }
    return NULL;
}

/* Code written to a page is seen by the instruction caches only when the data cache has been cleaned to the
 * point of unification, line by line, and then every core's instruction cache has been invalidated: an
 * instruction cache does not snoop the data cache. */
static void clean_to_pou(const void *page)
{
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    uint64_t line = 4ull << ((ctr >> 16) & 0xf);                /* smallest data cache line */
    for (uint64_t at = (uint64_t)(uintptr_t)page, end = at + PAGE_SIZE; at < end; at += line)
        __asm__ volatile("dc cvau, %0" : : "r"(at) : "memory");
}

void mm_flush_dcache(const void *page)
{
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    uint64_t line = 4ull << ((ctr >> 16) & 0xf);
    for (uint64_t at = (uint64_t)(uintptr_t)page, end = at + PAGE_SIZE; at < end; at += line)
        __asm__ volatile("dc civac, %0" : : "r"(at) : "memory");
    __asm__ volatile("dsb sy" : : : "memory");
}

static void invalidate_icache(void)
{
    __asm__ volatile("dsb ish\n\tic ialluis\n\tdsb ish\n\tisb" : : : "memory");
}

void mm_sync_code(const void *page)
{
    clean_to_pou(page);
    invalidate_icache();
}

void mm_sync_pages(void *const *pages, unsigned n)
{
    for (unsigned i = 0; i < n; i++) if (pages[i]) clean_to_pou(pages[i]);
    invalidate_icache();
}

/* ASIDs 1 to 255 (0 is the kernel's own table). There are at most MAX_TASKS processes and each has one address
 * space, two while it loads a new program, so they do not run out; if they did, no memory is what is said. */
_Static_assert(2 * (MAX_TASKS - 1) <= 255, "not enough ASIDs for the task table");
static uint32_t asids[8];           /* one bit each; interrupts masked */
static unsigned asid_last;          /* the next search starts behind it: a freed one rests as long as it can */

static int asid_take(void)
{
    int got = 0;
    irq_state_t f = arch_irq_save();
    for (unsigned n = 0; n < 255 && !got; n++) {
        unsigned id = (asid_last + n) % 255 + 1;
        if (!(asids[id / 32] & (1u << (id % 32)))) { asids[id / 32] |= 1u << (id % 32); got = (int)id; asid_last = id; }
    }
    arch_irq_restore(f);
    return got;
}

static void asid_free(unsigned id)
{
    irq_state_t f = arch_irq_save();
    asids[id / 32] &= ~(1u << (id % 32));
    arch_irq_restore(f);
}

void mm_init(void) { }

int mm_create(struct mm *mm)
{
    int asid = asid_take();
    if (!asid) return -12;
    mm->l1 = page_alloc(1);
    if (!mm->l1) { asid_free((unsigned)asid); return -12; }
    for (unsigned i = 0; i < KERNEL_L1; i++) mm->l1[i] = l1_table[i];
    mm->asid = (uint8_t)asid;
    mm->pages = mm->kept = 0;
    mm->tables = 1;
    tlb_flush_asid(mm);                             /* forget, on every core, what the last owner of this ASID had mapped */
    return 0;
}

static uint64_t prot_bits(int prot)
{
    uint64_t b = PTE_PAGE | PTE_SH | PTE_AF | PTE_NG | PTE_PXN;
    b |= (prot & MM_UC) ? PTE_ATTR0 : (prot & MM_WC) ? PTE_ATTR2 : PTE_ATTR1;
    if (prot & MM_R) b |= PTE_USER;     /* without it the page stays where it is, out of the program's reach */
    if (!(prot & MM_W)) b |= PTE_RO;
    if (prot & MM_X) b |= PTE_SW_X;
    if (!(prot & MM_X)) b |= PTE_UXN;       /* writable and executable: who may ask that is decided above (code_refused) */
    if (prot & MM_KEEP) b |= PTE_SW_KEEP;
    if (prot & MM_SHARED) b |= PTE_SW_SHARED;
    return b;
}

int mm_map(struct mm *mm, uint64_t va, void *page, int prot)
{
    uint64_t *e = walk(mm, va, true, mm);
    if (!e) return -12;
    if (*e & PTE_VALID) {                                       /* replace: drop what was there */
        uint64_t old = *e;
        *e = 0;
        tlb_flush_page(mm, va);
        if (old & PTE_NOT_PRIVATE) mm->kept--;
        if (!(old & PTE_SW_KEEP)) page_free(phys_to_virt(old & PTE_ADDR));
        mm->pages--;
    }
    if ((prot & MM_X) && !(prot & (MM_KEEP | MM_CLEAN))) mm_sync_code(page);    /* also W+X: the page's last owner's code */
    *e = virt_to_phys(page) | prot_bits(prot);
    pte_sync();                                                 /* this entry and the table entries walk() made */
    mm->pages++;
    if (prot & (MM_KEEP | MM_SHARED)) mm->kept++;
    return 0;
}

static int cache_of(uint64_t e)
{
    uint64_t attr = e & PTE_ATTRS;
    return attr == PTE_ATTR0 ? MM_UC : attr == PTE_ATTR2 ? MM_WC : 0;
}

void *mm_lookup(const struct mm *mm, uint64_t va, int *prot)
{
    uint64_t *e = walk(mm, va, false, NULL);
    if (!e || !(*e & PTE_VALID)) return NULL;
    if (prot) *prot = ((*e & PTE_USER) ? MM_R : 0) | ((*e & PTE_RO) ? 0 : MM_W) | ((*e & PTE_SW_X) ? MM_X : 0) | ((*e & PTE_SW_KEEP) ? MM_KEEP : 0) |
                      ((*e & PTE_SW_SHARED) ? MM_SHARED : 0) | ((*e & PTE_SW_COW) ? MM_COW : 0) | cache_of(*e);
    return phys_to_virt(*e & PTE_ADDR);
}

/* A private page that may not be written in place: another address space or the kernel has it too */
static bool private_shared(uint64_t e) { return !(e & PTE_NOT_PRIVATE) && page_refs(phys_to_virt(e & PTE_ADDR)) > 1; }

/* true: the page became executable and was cleaned; the caller invalidates the instruction caches. A shared
 * private page stays read-only, marked to be copied. */
static bool protect_entry(struct mm *mm, uint64_t *e, uint64_t va, int prot)
{
    uint64_t cow = *e & PTE_SW_COW;
    if ((prot & MM_W) && (*e & PTE_RO) && !cow && private_shared(*e)) cow = PTE_SW_COW;
    if (cow) prot &= ~MM_W;
    bool code = (prot & MM_X) && !(prot & MM_W) && !(*e & PTE_SW_X);
    if (code) clean_to_pou(phys_to_virt(*e & PTE_ADDR));
    *e = (*e & (PTE_ADDR | PTE_NOT_PRIVATE)) | (prot_bits(prot | cache_of(*e)) & ~PTE_NOT_PRIVATE) | cow;
    tlb_flush_page(mm, va);
    return code;
}

int mm_fork(struct mm *dst, struct mm *src)
{
    uint64_t *e;
    bool shared = false, code = false;
    int r = 0;
    /* the low window, then all from USER_BASE up */
    for (uint64_t va = USER_LOW_BASE;; va += PAGE_SIZE) {
        e = next_mapped(src, &va, va < USER_BASE ? USER_LOW_END : USER_TOP);
        if (!e && va < USER_BASE) {
            va = USER_BASE;
            e = next_mapped(src, &va, USER_TOP);
        }
        if (!e) break;
        uint64_t *d = walk(dst, va, true, dst), old = *e;
        if (!d) { r = -12; break; }
        void *page = phys_to_virt(old & PTE_ADDR);
        if (old & PTE_SW_KEEP) *d = old;                        /* not the pool's: nothing to count */
        else if ((old & (PTE_SW_SHARED | PTE_SW_COW | PTE_RO))) {
            /* a shared object's page, one shared since an earlier fork, or one nobody may write in place */
            if (!page_ref(page)) {
                if (old & PTE_SW_SHARED) { r = -12; break; }
                goto copy;
            }
            *d = old;
        } else if (page_refs(page) == 1 && page_ref(page)) {
            *e = *d = old | PTE_RO | PTE_SW_COW;
            shared = true;
        } else {
        copy:;          /* pinned while the kernel reads into it, or 65535 users: the child gets its own */
            void *c = page_alloc(1);
            if (!c) { r = -12; break; }
            memcpy(c, page, PAGE_SIZE);
            if (old & PTE_SW_X) { clean_to_pou(c); code = true; }
            *d = (old & ~PTE_ADDR) | virt_to_phys(c);
        }
        dst->pages++;
        if (*d & PTE_NOT_PRIVATE) dst->kept++;
    }
    pte_sync();
    if (code) invalidate_icache();      /* code pages the child got as copies */
    if (shared) tlb_flush_asid(src);
    return r;
}

int mm_unshare(struct mm *mm, uint64_t va, int prot)
{
    uint64_t *e = walk(mm, va, false, NULL);
    if (!e || !(*e & PTE_VALID)) return -14;
    if ((prot & MM_X) && !(*e & PTE_SW_X)) clean_to_pou(phys_to_virt(*e & PTE_ADDR));
    *e = (*e & (PTE_ADDR | PTE_NOT_PRIVATE)) | (prot_bits((prot & ~MM_COW) | cache_of(*e)) & ~PTE_NOT_PRIVATE);
    tlb_flush_page(mm, va);
    if (prot & MM_X) invalidate_icache();
    return 0;
}

int mm_protect(struct mm *mm, uint64_t va, int prot)
{
    uint64_t *e = walk(mm, va, false, NULL);
    if (!e || !(*e & PTE_VALID)) return -14;
    if (protect_entry(mm, e, va, prot)) invalidate_icache();
    return 0;
}

void mm_protect_range(struct mm *mm, uint64_t start, uint64_t end, int prot)
{
    uint64_t *e;
    bool code = false;
    for (uint64_t va = start; (e = next_mapped(mm, &va, end)); va += PAGE_SIZE) code |= protect_entry(mm, e, va, prot);
    if (code) invalidate_icache();                  /* once for the range, not once per page */
}

void mm_unmap(struct mm *mm, uint64_t va, unsigned npages)
{
    uint64_t end = va + (uint64_t)npages * PAGE_SIZE, *e;
    for (; (e = next_mapped(mm, &va, end)); va += PAGE_SIZE) {
        uint64_t old = *e;
        *e = 0;
        tlb_flush_page(mm, va);
        if (old & PTE_NOT_PRIVATE) mm->kept--;
        if (!(old & PTE_SW_KEEP)) page_free(phys_to_virt(old & PTE_ADDR));
        mm->pages--;
    }
}

void mm_destroy(struct mm *mm)
{
    if (!mm->l1) return;
    for (unsigned a = 0; a < 512; a++) {
        if (a && a < KERNEL_L1) continue;               /* the kernel's */
        if (!(mm->l1[a] & PTE_VALID)) continue;
        uint64_t *l2 = (uint64_t *)phys_to_virt(mm->l1[a] & PTE_ADDR);
        for (unsigned b = 0; b < 512; b++) {
            if (!(l2[b] & PTE_VALID)) continue;
            uint64_t *l3 = (uint64_t *)phys_to_virt(l2[b] & PTE_ADDR);
            for (unsigned c = 0; c < 512; c++)
                if ((l3[c] & PTE_VALID) && !(l3[c] & PTE_SW_KEEP)) page_free(phys_to_virt(l3[c] & PTE_ADDR));
            page_free(l3);
#ifdef C3_TESTS
            mm_test_teardown();
#endif
        }
        page_free(l2);
    }
    page_free(mm->l1);
    mm->l1 = NULL;
    mm->pages = mm->kept = mm->tables = 0;
    tlb_flush_asid(mm);
    asid_free(mm->asid);                /* only now: nothing of it is left in any core's TLB */
}

void mm_switch(const struct mm *mm)
{
    uint64_t want = mm ? (virt_to_phys(mm->l1) | ((uint64_t)mm->asid << 48)) : virt_to_phys(l1_table);
    uint64_t have;
    __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(have));
    if (have != want) __asm__ volatile("msr ttbr0_el1, %0\n\tisb" : : "r"(want) : "memory");
    if (current_task) smp_mm_set((void *)(uintptr_t)mm);    /* which cores have which address space loaded (smp.h) */
}
