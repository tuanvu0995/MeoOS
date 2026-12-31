/* First-fit allocator over one or more ranges of RAM. Each block records its owner task so it can be reclaimed
 * when the task dies. The ranges are searched in the order they were added: memory below 4 GB comes first, so
 * that buffers stay within a 32-bit device's reach for as long as there is such memory. */
#include "kernel.h"

extern uint8_t _heap_start[];

#define HALIGN (2 * sizeof(void *))    /* 8 bytes on 32-bit, 16 on 64-bit targets */

struct hdr {
    size_t   size;      /* size including header, bit 0 = in use */
    int16_t  owner;
    uint16_t magic;
} __attribute__((aligned(2 * sizeof(void *))));
#define HMAGIC 0xC305
#define USED(h)  ((h)->size & 1u)
#define SIZE(h)  ((h)->size & ~(size_t)1)
#define NEXT(h)  ((struct hdr *)((uint8_t *)(h) + SIZE(h)))

#define REGIONS  64
#define REGION_MIN (64u * 1024)

static struct region { struct hdr *first, *end; } region[REGIONS];
static int nregions;

static void add_region(uintptr_t base, uintptr_t end)
{
    base = (base + HALIGN - 1) & ~(uintptr_t)(HALIGN - 1);
    end &= ~(uintptr_t)(HALIGN - 1);
    if (end <= base || end - base < REGION_MIN || nregions == REGIONS) return;
    struct region *r = &region[nregions];
    r->first = (struct hdr *)base;
    r->end = (struct hdr *)end;
    r->first->size = end - base;
    r->first->owner = OWNER_KERNEL;
    r->first->magic = HMAGIC;
    nregions++;
}

/* A platform whose RAM is in several pieces reports the others here, one per call, made reachable for the
 * kernel; the default has none. Called after the first range is usable, so it may allocate. */
__attribute__((weak)) bool platform_ram_more(unsigned n, uintptr_t *base, uintptr_t *end) { return false; }

/* The heap is the RAM after the image; where there is a page pool of user processes, platform_ram() ends at it */
void heap_init(void)
{
    uintptr_t base, end, image = (uintptr_t)_heap_start;
    platform_ram(&base, &end);
    /* the heap is everything after the image, or the whole range if the image is somewhere else */
    add_region(image > base && image < end ? image : base, end);
    for (unsigned n = 0; platform_ram_more(n, &base, &end); n++) add_region(base, end);
}

/* Requests above this, far more than any one object of the kernel, are refused before the header and the
 * rounding are added, so that no size can wrap into a small block. */
#define KMALLOC_MAX ((size_t)1 << 30)

/* First fit in one region; NULL if nothing there is large enough. Interrupts masked. */
static void *take(const struct region *r, size_t need, int owner)
{
    for (struct hdr *h = r->first; h < r->end; h = NEXT(h)) {
        if (USED(h)) continue;
        /* merge the free blocks that follow */
        while (NEXT(h) < r->end && !USED(NEXT(h))) h->size += SIZE(NEXT(h));
        if (SIZE(h) < need) continue;
        if (SIZE(h) - need >= sizeof(struct hdr) + HALIGN) {
            struct hdr *rest = (struct hdr *)((uint8_t *)h + need);
            rest->size = SIZE(h) - need;
            rest->owner = OWNER_KERNEL;
            rest->magic = HMAGIC;
            h->size = need;
        }
        h->size |= 1u;
        h->owner = (int16_t)owner;
        h->magic = HMAGIC;
        return h + 1;
    }
    return NULL;
}

static void *alloc(size_t n, int owner, bool below_4g)
{
    if (n > KMALLOC_MAX) return NULL;
    size_t need = (n + sizeof(struct hdr) + HALIGN - 1) & ~(HALIGN - 1);
    void *ret = NULL;
    irq_state_t f = arch_irq_save();
    for (int i = 0; i < nregions && !ret; i++)
        if (!below_4g || virt_to_phys(region[i].end) <= 0x100000000ull) ret = take(&region[i], need, owner);
    arch_irq_restore(f);
    return ret;
}

void *kmalloc_owner(size_t n, int owner) { return alloc(n, owner, false); }
void *kmalloc_low(size_t n, int owner) { return alloc(n, owner, true); }

int heap_caller(void)
{
    /* a thread's memory belongs to its app, so it stays valid until the whole app ends */
    return !current_task ? OWNER_KERNEL : current_task->app ? current_task->app : current_task->id;
}

void *kmalloc(size_t n) { return kmalloc_owner(n, heap_caller()); }

void kfree(void *p)
{
    if (!p) return;
    struct hdr *h = (struct hdr *)p - 1;
    irq_state_t f = arch_irq_save();
    if (h->magic == HMAGIC && USED(h)) h->size &= ~(size_t)1;
    else kprintf("[heap] kfree of invalid pointer %p\n", p);
    arch_irq_restore(f);
}

void heap_free_owner(int owner)
{
    irq_state_t f = arch_irq_save();
    for (int i = 0; i < nregions; i++)
        for (struct hdr *h = region[i].first; h < region[i].end; h = NEXT(h))
            if (USED(h) && h->owner == owner) h->size &= ~(size_t)1;
    arch_irq_restore(f);
}

void heap_stats(size_t *total, size_t *used, size_t *largest_free, uint32_t *blocks)
{
    size_t all = 0, u = 0, big = 0;
    uint32_t nb = 0;
    irq_state_t f = arch_irq_save();
    for (int i = 0; i < nregions; i++) {
        size_t run = 0;
        all += (size_t)((uint8_t *)region[i].end - (uint8_t *)region[i].first);
        for (struct hdr *h = region[i].first; h < region[i].end; h = NEXT(h)) {
            nb++;
            if (USED(h)) { u += SIZE(h); run = 0; }
            else { run += SIZE(h); if (run > big) big = run; }
        }
    }
    arch_irq_restore(f);
    *total = all;
    *used = u;
    *largest_free = big;
    *blocks = nb;
}

/* C library names used by third-party code (littlefs). Kernel-owned: they outlive the calling task. */
void *malloc(size_t n) { return kmalloc_owner(n, OWNER_KERNEL); }
void free(void *p) { kfree(p); }

static void *resize(void *p, size_t size, bool kernel_owned)
{
    if (!p) return kernel_owned ? malloc(size) : kmalloc(size);
    if (!size) { kfree(p); return NULL; }
    struct hdr *h = (struct hdr *)p - 1;
    size_t old = SIZE(h) - sizeof(struct hdr);
    if (size <= old) return p;
    void *n = kmalloc_owner(size, h->owner);
    if (!n) return NULL;
    memcpy(n, p, old);
    kfree(p);
    return n;
}

void *realloc(void *p, size_t size) { return resize(p, size, true); }
void *krealloc(void *p, size_t size) { return resize(p, size, false); }

void *kcalloc(size_t n, size_t size)
{
    if (size && n > (size_t)-1 / size) return NULL;
    void *p = kmalloc(n * size);
    if (p) memset(p, 0, n * size);
    return p;
}

void heap_set_owner(void *p, int owner)
{
    if (p) ((struct hdr *)p - 1)->owner = (int16_t)owner;
}

#ifdef C3OS_TEST
/* Test hook (TEST=1 builds only): every used block as "owner size address", for finding leaks by comparing two dumps */
void heap_test_dump(void (*line)(int owner, uint32_t size, void *p))
{
    for (int i = 0; i < nregions; i++)
        for (struct hdr *h = region[i].first; h < region[i].end; h = NEXT(h))
            if (USED(h)) line(h->owner, (uint32_t)SIZE(h), h + 1);
}
#endif
