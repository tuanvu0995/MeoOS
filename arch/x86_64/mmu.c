/* Kernel page tables for x86-64 (the layout is in layout.h). start64 enters on the tables early_paging()
 * built; mmu_init() gives them their final shape (docs/system/immutable.md). Nothing is both writable and
 * executable:
 *   lower half                                 not mapped: a NULL pointer faults, user processes get it later
 *   image: code (_start.._text_end)            read-only, executable
 *   image: constants (_text_end.._rx_end)      read-only, never executable
 *   image: data, .bss (_rx_end.._end)          read/write, never executable
 *   image: driver modules (kernel/module.c)    data at first; a loaded module's code then becomes read-only and
 *                                              executable, its constants read-only (x86_image_protect)
 *   direct map: usable RAM                     read/write, never executable; the image is not in it
 *   direct map: device memory                  mapped on request by arch_map_io(), uncached or write-combining
 * The image is mapped with 4 KB pages so the three parts need no padding between them.
 * Per-process address spaces (include/mm.h): mmu_user.c. */
#include "kernel.h"
#include "bootinfo.h"

#define PTE_P   1ull
#define PTE_W   2ull
#define PTE_PWT (1ull << 3)
#define PTE_PCD (1ull << 4)
#define PTE_PS  (1ull << 7)
#define PTE_G   (1ull << 8)          /* the kernel's mappings stay in the TLB across address spaces */
#define PTE_NX  (1ull << 63)
#define PTE_ADDR 0x000ffffffffff000ull
#define MB2     0x200000ull
#define GB1     0x40000000ull

/* Page attribute table: entry 1 (PWT alone), write-through by default and unused here, becomes
 * write-combining. Entry 0 stays write-back, entry 3 (PCD | PWT) stays uncached. */
#define CACHE_UC    (PTE_PCD | PTE_PWT)
#define CACHE_WC    PTE_PWT

extern uint64_t boot_pml4[512], boot_pd_low[4 * 512], boot_pd_kernel[512];
extern uint8_t _start[], _text_end[], _rx_end[], _end[];

static void flush_tlb(void)
{
    __asm__ volatile("mov %0, %%cr3" : : "r"(virt_to_phys(boot_pml4)) : "memory");
}

static bool usable_ram(uint64_t a, uint64_t b)      /* does [a, b) touch RAM the kernel may use? */
{
    for (uint32_t i = 0; i < boot_info.nmem; i++) {
        const struct boot_mem *m = &boot_info.mem[i];
        if (m->type == BOOT_MEM_USABLE && m->base < b && m->base + m->size > a) return true;
    }
    return false;
}

/* Is every 4 KB page of the 2 MB at 'a' usable RAM? */
static bool all_usable(uint64_t a)
{
    for (uint64_t p = a; p < a + MB2; p += 4096)
        if (!usable_ram(p, p + 4096)) return false;
    return true;
}

/* Page-table pages: a small pool inside the image (needed before the heap exists), then the heap */
#define POOL_PAGES 96                   /* the image at 4 KB, partly usable 2 MB areas, early device mappings */
static uint64_t pool[POOL_PAGES][512] __attribute__((aligned(4096)));
static unsigned pool_used;

static uint64_t *table_alloc(void)
{
    if (pool_used < POOL_PAGES) return pool[pool_used++];
    uint8_t *block = kmalloc_owner(2 * 4096, OWNER_KERNEL);
    if (!block) return NULL;
    uint64_t *t = (uint64_t *)(((uintptr_t)block + 4095) & ~(uintptr_t)4095);
    memset(t, 0, 4096);
    return t;
}

/* The table an entry points to. Tables lie in the image (the boot tables, the pool) or in the heap. */
static uint64_t *table_at(uint64_t entry)
{
    uint64_t phys = entry & PTE_ADDR, off = phys - x86_kernel_phys;
    return phys >= x86_kernel_phys && off < (uint64_t)(_end - _start) ? (uint64_t *)(_start + off) : phys_to_virt(phys);
}

/* The table an entry points to, creating it if the entry is empty. NULL: out of memory. */
static uint64_t *next(uint64_t *entry)
{
    if (!(*entry & PTE_P)) {
        uint64_t *t = table_alloc();
        if (!t) return NULL;
        *entry = virt_to_phys(t) | PTE_P | PTE_W;
    }
    return table_at(*entry);
}

void mmu_init(void)
{
    wrmsr(MSR_PAT, PAT_VALUE);

    uint64_t kphys = x86_kernel_phys, size = (uint64_t)(_end - _start);
    uint64_t text = (uint64_t)(_text_end - _start), ro = (uint64_t)(_rx_end - _start);
    /* The image, page by page. The tables come from the pool; the 2 MB pages of early_paging() stay in
     * place until the last entry of their replacement is written. */
    for (uint64_t i = 0; i < 512; i++) {
        uint64_t base = i * MB2, *pt;
        if (base >= size) { boot_pd_kernel[i] = 0; continue; }
        if (!(pt = table_alloc())) for (;;) __asm__ volatile("cli\n\thlt");   /* cannot happen: the pool is sized for it */
        for (uint64_t k = 0; k < 512; k++) {
            uint64_t off = base + k * 4096;
            pt[k] = off >= size ? 0 : (kphys + off) | PTE_P | PTE_G | (off < text ? 0 : PTE_NX) | (off < ro ? 0 : PTE_W);
        }
        boot_pd_kernel[i] = virt_to_phys(pt) | PTE_P | PTE_W;
    }
    /* The first 4 GB of the direct map: usable RAM only, so that nothing the firmware reserved is mapped
     * write-back. 2 MB pages where all of it is usable, else 4 KB pages; around the image, 4 KB pages that
     * leave the image itself out. Should the pool run short, a partly usable area is mapped whole. */
    for (uint64_t i = 0; i < 4 * 512; i++) {
        uint64_t a = i * MB2, *pt;
        bool ram = usable_ram(a, a + MB2);
        bool image = a + MB2 > kphys && a < kphys + size;
        if (!image && (!ram || pool_used + 8 >= POOL_PAGES || all_usable(a))) {
            boot_pd_low[i] = ram ? a | PTE_P | PTE_W | PTE_PS | PTE_NX | PTE_G : 0;
            continue;
        }
        boot_pd_low[i] = 0;
        if (!ram || !(pt = table_alloc())) continue;
        for (uint64_t k = 0; k < 512; k++) {
            uint64_t p = a + k * 4096;
            pt[k] = (p >= kphys && p < kphys + size) || !usable_ram(p, p + 4096) ? 0 : p | PTE_P | PTE_W | PTE_NX | PTE_G;
        }
        boot_pd_low[i] = virt_to_phys(pt) | PTE_P | PTE_W;
    }
    boot_pml4[0] = 0;                               /* the identity map was only for the jump in start64 */
    flush_tlb();
    uint64_t cr4;
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    __asm__ volatile("mov %0, %%cr4" : : "r"(cr4 | (1ull << 7)));  /* PGE; a change of a global mapping needs invlpg */
}

/* Map [a, end), in whole pages, into the direct map with 'flags': large pages where the range allows, 1 GB ones
 * only if 'huge'. What is mapped already is left as it is. Returns how far it got: end, or less when there was no
 * memory left for a table. Interrupts masked. */
static uint64_t map_range(uint64_t a, uint64_t end, uint64_t flags, bool huge)
{
    while (a < end) {
        uint64_t v = DMAP_BASE + a, *t, *e;
        if (!(t = next(&boot_pml4[(v >> 39) & 511]))) return a;
        e = &t[(v >> 30) & 511];
        if (*e & PTE_PS) { a = (a | (GB1 - 1)) + 1; continue; }
        if (huge && !(*e & PTE_P) && !(a & (GB1 - 1)) && end - a >= GB1) { *e = a | flags | PTE_PS; a += GB1; continue; }
        if (!(t = next(e))) return a;
        e = &t[(v >> 21) & 511];
        if (*e & PTE_PS) { a = (a | (MB2 - 1)) + 1; continue; }             /* already mapped by a large page */
        if (!(*e & PTE_P) && !(a & (MB2 - 1)) && end - a >= MB2) { *e = a | flags | PTE_PS; a += MB2; continue; }
        if (!(t = next(e))) return a;
        e = &t[(v >> 12) & 511];
        if (!(*e & PTE_P)) *e = a | flags;
        a += 4096;
    }
    return end;
}

static bool has_gb_pages(void)
{
    uint32_t r[4];
    cpuid(0x80000000u, 0, r);
    if (r[0] < 0x80000001u) return false;
    cpuid(0x80000001u, 0, r);
    return (r[3] >> 26) & 1;
}

/* Usable RAM, write-back: every byte of [lo, hi) is RAM the kernel may use, so a 1 GB page covers nothing else */
uint64_t x86_map_ram(uint64_t lo, uint64_t hi)
{
    if (hi > (1ull << 46)) hi = 1ull << 46;
    if (lo >= hi) return lo;
    irq_state_t f = arch_irq_save();
    uint64_t got = map_range(lo, hi, PTE_P | PTE_W | PTE_NX | PTE_G, has_gb_pages());
    arch_irq_restore(f);
    return got > hi ? hi : got;
}

/* Device memory (a BAR, a firmware table, a framebuffer) at any physical address: it appears in the direct
 * map, in 2 MB pages where the range allows and 4 KB pages otherwise. The kind of caching is
 * set in the page attributes, so they do not depend on what the firmware put into the MTRRs. Mappings are
 * never removed; a page that is already mapped (RAM, or an earlier request) keeps the attributes it has. */
void *arch_map_io(uint64_t phys, size_t size, int cache)
{
    if (!phys || !size || phys + size < phys || phys + size > (1ull << 46)) return NULL;
    uint64_t flags = PTE_P | PTE_W | PTE_NX | PTE_G | (cache == IO_WRITE_COMBINE ? CACHE_WC : cache == IO_CACHED ? 0 : CACHE_UC);
    uint64_t a = phys & ~0xfffull, end = (phys + size + 0xfff) & ~0xfffull;
    irq_state_t f = arch_irq_save();
    bool ok = map_range(a, end, flags, false) >= end;
    arch_irq_restore(f);
    return ok ? phys_to_virt(phys) : NULL;
}

#ifdef CONFIG_MODULES
/* Change the rights of whole pages of the kernel image, for the code of a driver module (kernel/module.c). A page is
 * never writable and executable at once. */
void x86_image_protect(uint64_t va, unsigned npages, bool write, bool exec)
{
    if (!npages || (write && exec)) return;
    for (unsigned i = 0; i < npages; i++) {
        uint64_t off = va - (uint64_t)(uintptr_t)_start + i * 4096ull;
        uint64_t *pte = &table_at(boot_pd_kernel[off / MB2])[(off / 4096) % 512];
        __atomic_store_n(pte, (*pte & ~(PTE_W | PTE_NX)) | (write ? PTE_W : 0) | (exec ? 0 : PTE_NX), __ATOMIC_RELEASE);
    }
    uint64_t f = arch_irq_save();
    x86_tlb_flush(va, npages);
    if (smp_ncpus > 1) x86_tlb_shootdown(NULL, va, npages);
    arch_irq_restore(f);
}
#endif
