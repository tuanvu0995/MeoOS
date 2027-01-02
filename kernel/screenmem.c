/* Buffers as large as the screen (include/page.h): the scene of the display server, the backing of the display
 * device and of the boot screen. 8 MB each at 1920x1080, so they are pages of the pool, which grows with the
 * installed RAM, and not blocks of the kernel heap, which does not (docs/kernel/overview.md, "Memory"). */
#include "kernel.h"
#include "page.h"
#include "pci.h"

static unsigned pages_of(size_t bytes) { return (unsigned)(PAGE_ALIGN(bytes) / PAGE_SIZE); }

void *screen_alloc(size_t bytes)
{
    void *p = page_alloc(pages_of(bytes));
    return p ? p : dma_alloc(bytes, PAGE_SIZE, 0, NULL);
}

void screen_free(void *p, size_t bytes)
{
    if (page_is_pool(p)) page_free_n(p, pages_of(bytes));
    else dma_free(p);
}
