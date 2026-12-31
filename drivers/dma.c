/* Memory for device DMA (include/pci.h). The kernel maps RAM in one piece, so a heap block is physically
 * contiguous; virt_to_phys() gives the address a device uses. */
#include "kernel.h"
#include "pci.h"

void *dma_alloc(size_t size, size_t align, unsigned flags, uint64_t *phys)
{
    if (align < 2 * sizeof(void *)) align = 2 * sizeof(void *);
    if (align & (align - 1)) return NULL;
    size_t need = size + align + sizeof(void *);
    uint8_t *block = flags & DMA_BELOW_4G ? kmalloc_low(need, OWNER_KERNEL) : kmalloc_owner(need, OWNER_KERNEL);
    if (!block) return NULL;
    uintptr_t p = ((uintptr_t)block + sizeof(void *) + align - 1) & ~(uintptr_t)(align - 1);
    if ((flags & DMA_BELOW_4G) && virt_to_phys((void *)p) + size > 0x100000000ull) { kfree(block); return NULL; }
    ((void **)p)[-1] = block;                   /* for dma_free() */
    memset((void *)p, 0, size);
    if (phys) *phys = virt_to_phys((void *)p);
    return (void *)p;
}

void dma_free(void *p)
{
    if (p) kfree(((void **)p)[-1]);
}
