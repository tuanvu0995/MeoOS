/* Per-process page tables for x86-64 (include/mm.h): four levels, 48-bit addresses.
 *
 * A process has its own top-level table (PML4). Its upper half is the kernel's (mmu.c: global, supervisor only),
 * copied when the address space is made; its lower half is the process's alone. User pages are never executable
 * for the kernel (SMEP, user.c) and executable for the program only when MM_X. */
#include "kernel.h"
#include "mm.h"

#define PTE_P        1ull
#define PTE_W        2ull
#define PTE_U        (1ull << 2)
#define PTE_PWT      (1ull << 3)        /* alone: write combining, PAT entry 1 (mmu.c) */
#define PTE_PCD      (1ull << 4)        /* with PWT: not cached */
#define PTE_SW_KEEP  (1ull << 9)        /* software bit: page does not come from the pool */
#define PTE_SW_SHARED (1ull << 10)      /* software bit: a page of a shared object */
#define PTE_SW_COW   (1ull << 11)       /* software bit: a private page shared since a fork, read-only until copied */
#define PTE_NX       (1ull << 63)
#define PTE_ADDR     0x000ffffffffff000ull
#define PTE_NOT_PRIVATE (PTE_SW_KEEP | PTE_SW_SHARED)

#define LEVELS       4
#define USER_SLOTS   256                /* top-level entries of the lower half */

extern uint64_t boot_pml4[512];         /* the kernel's own table (start.S) */

static inline unsigned shift_of(int level) { return 39 - 9 * (unsigned)level; }
static inline unsigned idx(uint64_t va, int level) { return (unsigned)(va >> shift_of(level)) & 511; }
static inline uint64_t *table_of(uint64_t entry) { return (uint64_t *)phys_to_virt(entry & PTE_ADDR); }

extern uint8_t _start[], _end[];

/* The kernel's address of the page an entry maps: the one mm_map() was given. A page of the system image lies
 * in the image, which is not part of the direct map; every other page is RAM. */
static void *page_of(uint64_t entry)
{
    uint64_t off = (entry & PTE_ADDR) - x86_kernel_phys;
    return off < (uint64_t)(_end - _start) ? (void *)(_start + off) : phys_to_virt(entry & PTE_ADDR);
}

static uint64_t cr3_read(void)
{
    uint64_t v;
    __asm__ volatile("mov %%cr3, %0" : "=r"(v));
    return v;
}

/* The one place that makes translations of an address space go away: npages from va, or all of it where that is
 * more than a flush of single pages is worth. A core that does not have it loaded has nothing of it in its TLB
 * (a load of CR3 drops every entry that is not global); those that have are asked, all at once. The kernel's own
 * pages are not its business: mmu.c only adds to them, but for the pages of a driver module, where
 * x86_image_protect() asks the other cores itself. Returns when no core can
 * use the old translations: only then may a page be freed. */
#define FLUSH_ALL_ABOVE 32
static void tlb_shootdown(const struct mm *mm, uint64_t va, uint64_t npages)
{
    if (npages > FLUSH_ALL_ABOVE) npages = 0;                   /* 0: every user page */
    /* In one piece: a task that moved between the two would leave its new core, which the request passes over,
     * with what it had loaded for another thread */
    irq_state_t f = arch_irq_save();
    if (cr3_read() == virt_to_phys(mm->l1)) x86_tlb_flush(va, (unsigned)npages);
    if (smp_ncpus > 1) x86_tlb_shootdown(mm, va, (unsigned)npages);
    arch_irq_restore(f);
}

/* The kernel's half is shared by copying its top-level entries, so every one it can ever use exists before the
 * first copy is made: the direct map grows with arch_map_io(), up to the physical addresses the CPU has. */
void mm_init(void)
{
    uint32_t r[4], bits = 36;
    cpuid(0x80000000u, 0, r);
    if (r[0] >= 0x80000008u) { cpuid(0x80000008u, 0, r); bits = r[0] & 0xff; }
    unsigned first = idx(DMAP_BASE, 0);
    unsigned slots = bits <= 39 ? 1 : bits >= 46 ? 128 : 1u << (bits - 39);
    for (unsigned i = first; i < first + slots; i++) {
        if (boot_pml4[i] & PTE_P) continue;
        void *t = page_alloc(1);
        if (!t) return;                             /* no page pool: no process can start either */
        irq_state_t f = arch_irq_save();            /* arch_map_io() fills the same entries */
        if (!(boot_pml4[i] & PTE_P)) { boot_pml4[i] = virt_to_phys(t) | PTE_P | PTE_W; t = NULL; }
        arch_irq_restore(f);
        if (t) page_free(t);
    }
}

static uint64_t *walk(const struct mm *mm, uint64_t va, bool create, struct mm *owner)
{
    if (va < PAGE_SIZE || va >= USER_TOP) return NULL;
    uint64_t *t = mm->l1;
    for (int level = 0; level < LEVELS - 1; level++) {
        uint64_t *e = &t[idx(va, level)];
        if (!(*e & PTE_P)) {
            if (!create) return NULL;
            task_nokill_enter();            /* the new table is nobody's until it is linked */
            void *n = page_alloc(1);
            if (!n) { task_nokill_leave(); return NULL; }
            owner->tables++;
            __asm__ volatile("" : : : "memory");        /* zeroed before it is linked */
            *e = virt_to_phys(n) | PTE_P | PTE_W | PTE_U;   /* the rights are the last level's */
            task_nokill_leave();
        }
        t = table_of(*e);
    }
    return &t[idx(va, LEVELS - 1)];
}

/* The entry of the first mapped page at or above *va and below end, with *va moved there; NULL: none. With
 * 'gone', of the first page that mm_unmap() has taken out of use and not yet freed. */
static uint64_t *next_page(const struct mm *mm, uint64_t *va, uint64_t end, bool gone)
{
    while (*va < end) {
        uint64_t *t = mm->l1;
        int level;
        for (level = 0; level < LEVELS - 1 && (t[idx(*va, level)] & PTE_P); level++) t = table_of(t[idx(*va, level)]);
        if (level < LEVELS - 1) {                       /* no table: all it would cover is unmapped */
            *va = (*va | ((1ull << shift_of(level)) - 1)) + 1;
            continue;
        }
        uint64_t *e = &t[idx(*va, LEVELS - 1)];
        if (gone ? *e && !(*e & PTE_P) : (*e & PTE_P) != 0) return e;
        *va += PAGE_SIZE;
    }
    return NULL;
}

/* x86 keeps the instruction caches coherent, but a core that is to run code another one has written must pass
 * a serialising instruction first. A load of CR3 and the return from an interrupt are such, a return by sysret is
 * not: one round makes every other core take an interrupt (docs/kernel/smp.md, "amd64"). */
void mm_sync_code(const void *page)
{
    (void)page;
    if (smp_ncpus > 1) x86_tlb_shootdown(NULL, 0, 1);
}
void mm_flush_dcache(const void *page)
{
    for (uintptr_t a = (uintptr_t)page, end = a + PAGE_SIZE; a < end; a += 64)
        __asm__ volatile("clflush (%0)" : : "r"(a) : "memory");
    __asm__ volatile("mfence" : : : "memory");
}
void mm_sync_pages(void *const *pages, unsigned n)
{
    (void)pages;
    if (n) mm_sync_code(NULL);
}

int mm_create(struct mm *mm)
{
    mm->l1 = page_alloc(1);
    if (!mm->l1) return -12;
    for (unsigned i = USER_SLOTS; i < 512; i++) mm->l1[i] = boot_pml4[i];
    mm->asid = 0;                       /* no PCID */
    mm->pages = mm->kept = 0;
    mm->tables = 1;
    return 0;
}

static uint64_t prot_bits(int prot)
{
    uint64_t b = PTE_P;
    if (prot & MM_R) b |= PTE_U;        /* without it the page stays where it is, out of the program's reach */
    if (prot & MM_W) b |= PTE_W;
    if (!(prot & MM_X) || !(prot & MM_R)) b |= PTE_NX;
    if (prot & MM_KEEP) b |= PTE_SW_KEEP;
    if (prot & MM_SHARED) b |= PTE_SW_SHARED;
    if (prot & MM_WC) b |= PTE_PWT;
    if (prot & MM_UC) b |= PTE_PCD | PTE_PWT;
    return b;
}

static int cache_of(uint64_t e) { return (e & PTE_PCD) ? MM_UC : (e & PTE_PWT) ? MM_WC : 0; }

/* Give up what an entry that no core uses any more held */
static void release(struct mm *mm, uint64_t *e)
{
    uint64_t old = *e;
    *e = 0;
    if (old & PTE_NOT_PRIVATE) mm->kept--;
    if (!(old & PTE_SW_KEEP)) page_free(page_of(old));
    mm->pages--;
}

int mm_map(struct mm *mm, uint64_t va, void *page, int prot)
{
    uint64_t *e = walk(mm, va, true, mm);
    if (!e) return -12;
    if (*e & PTE_P) {                                   /* replace */
        uint64_t old = *e;
        *e = old & ~PTE_P;
        tlb_shootdown(mm, va, 1);
        release(mm, e);
    }
    *e = virt_to_phys(page) | prot_bits(prot);          /* a missing translation is never cached: nothing to flush */
    mm->pages++;
    if (prot & (MM_KEEP | MM_SHARED)) mm->kept++;
    return 0;
}

/* A private page that may not be written in place: another address space or the kernel has it too */
static bool private_shared(uint64_t e) { return !(e & PTE_NOT_PRIVATE) && page_refs(page_of(e)) > 1; }

int mm_fork(struct mm *dst, struct mm *src)
{
    uint64_t *e;
    bool shared = false;
    int r = 0;
    for (uint64_t va = PAGE_SIZE; (e = next_page(src, &va, USER_TOP, false)); va += PAGE_SIZE) {
        uint64_t *d = walk(dst, va, true, dst), old = *e;
        if (!d) { r = -12; break; }
        void *page = page_of(old);
        if (old & PTE_SW_KEEP) *d = old;                        /* not the pool's: nothing to count */
        else if ((old & (PTE_SW_SHARED | PTE_SW_COW)) || !(old & PTE_W)) {
            /* a shared object's page, one shared since an earlier fork, or one nobody may write in place */
            if (!page_ref(page)) {
                if (old & PTE_SW_SHARED) { r = -12; break; }
                goto copy;
            }
            *d = old;
        } else if (page_refs(page) == 1 && page_ref(page)) {
            *e = *d = (old & ~PTE_W) | PTE_SW_COW;
            shared = true;
        } else {
        copy:;          /* pinned while the kernel reads into it, or 65535 users: the child gets its own */
            void *c = page_alloc(1);
            if (!c) { r = -12; break; }
            memcpy(c, page, PAGE_SIZE);
            *d = (old & ~PTE_ADDR) | virt_to_phys(c);
        }
        dst->pages++;
        if (*d & PTE_NOT_PRIVATE) dst->kept++;
    }
    if (shared) tlb_shootdown(src, 0, 0);
    return r;
}

int mm_unshare(struct mm *mm, uint64_t va, int prot)
{
    uint64_t *e = walk(mm, va, false, NULL);
    if (!e || !(*e & PTE_P)) return -14;
    *e = (*e & (PTE_ADDR | PTE_NOT_PRIVATE)) | (prot_bits((prot & ~MM_COW) | cache_of(*e)) & ~PTE_NOT_PRIVATE);
    tlb_shootdown(mm, va, 1);
    return 0;
}

void *mm_lookup(const struct mm *mm, uint64_t va, int *prot)
{
    uint64_t *e = walk(mm, va, false, NULL);
    if (!e || !(*e & PTE_P)) return NULL;
    if (prot) *prot = ((*e & PTE_U) ? MM_R : 0) | ((*e & PTE_W) ? MM_W : 0) | ((*e & PTE_NX) ? 0 : MM_X) |
                      ((*e & PTE_SW_KEEP) ? MM_KEEP : 0) | ((*e & PTE_SW_SHARED) ? MM_SHARED : 0) |
                      ((*e & PTE_SW_COW) ? MM_COW : 0) | cache_of(*e);
    return page_of(*e);
}

/* The caller drops the old translations. A shared private page stays read-only, marked to be copied. */
static void protect_entry(uint64_t *e, int prot)
{
    uint64_t cow = *e & PTE_SW_COW;
    if ((prot & MM_W) && !(*e & PTE_W) && !cow && private_shared(*e)) cow = PTE_SW_COW;
    if (cow) prot &= ~MM_W;
    *e = (*e & (PTE_ADDR | PTE_NOT_PRIVATE)) | (prot_bits(prot | cache_of(*e)) & ~PTE_NOT_PRIVATE) | cow;
}

int mm_protect(struct mm *mm, uint64_t va, int prot)
{
    uint64_t *e = walk(mm, va, false, NULL);
    if (!e || !(*e & PTE_P)) return -14;
    protect_entry(e, prot);
    tlb_shootdown(mm, va, 1);
    return 0;
}

void mm_protect_range(struct mm *mm, uint64_t start, uint64_t end, int prot)
{
    uint64_t *e;
    bool any = false;
    for (uint64_t va = start; (e = next_page(mm, &va, end, false)); va += PAGE_SIZE, any = true) protect_entry(e, prot);
    if (any) tlb_shootdown(mm, start, (end - start) / PAGE_SIZE);
}

void mm_unmap(struct mm *mm, uint64_t va, unsigned npages)
{
    uint64_t end = va + (uint64_t)npages * PAGE_SIZE, *e;
    bool any = false;
    /* out of use first, one round for all of them, then free: the entry itself keeps the page in between */
    for (uint64_t a = va; (e = next_page(mm, &a, end, false)); a += PAGE_SIZE, any = true) *e &= ~PTE_P;
    if (!any) return;
    tlb_shootdown(mm, va, npages);
    for (uint64_t a = va; (e = next_page(mm, &a, end, true)); a += PAGE_SIZE) release(mm, e);
}

/* Free a table of 'level' and all below it, the pool's pages it maps included */
static void destroy_table(uint64_t *t, int level)
{
    for (unsigned i = 0; i < 512; i++) {
        /* A page that mm_unmap() had taken out of use when its task was killed, before release(), is still in
         * its entry: not present, not empty, and still to be freed */
        if (!t[i]) continue;
        if (level < LEVELS - 1) destroy_table(table_of(t[i]), level + 1);
        else if (!(t[i] & PTE_SW_KEEP)) page_free(page_of(t[i]));
    }
    page_free(t);
#ifdef C3_TESTS
    if (level == LEVELS - 1) mm_test_teardown();
#endif
}

void mm_destroy(struct mm *mm)
{
    if (!mm->l1) return;
    for (unsigned a = 0; a < USER_SLOTS; a++)
        if (mm->l1[a] & PTE_P) destroy_table(table_of(mm->l1[a]), 1);
    page_free(mm->l1);
    mm->l1 = NULL;
    mm->pages = mm->kept = mm->tables = 0;
}

void mm_switch(const struct mm *mm)
{
    uint64_t want = virt_to_phys(mm ? mm->l1 : boot_pml4);
    if (cr3_read() != want) __asm__ volatile("mov %0, %%cr3" : : "r"(want) : "memory");
    if (current_task) smp_mm_set((void *)(uintptr_t)mm);
}
