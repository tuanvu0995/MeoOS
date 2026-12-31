/* The network stack's allocator (netmem.h) */
#include "kernel.h"
#include "arch.h"
#include "netmem.h"

#define LIMIT_MIN       ((size_t)4 << 20)
#define LIMIT_MAX       ((size_t)32 << 20)
#define LIMIT_DIVISOR   64              /* of the kernel heap */

union header { size_t size; _Alignas(16) uint8_t pad[16]; };

static size_t used, limit = LIMIT_MIN;

void netmem_init(void)
{
    size_t total, taken, largest;
    uint32_t blocks;
    heap_stats(&total, &taken, &largest, &blocks);
    size_t share = total / LIMIT_DIVISOR;
    limit = share < LIMIT_MIN ? LIMIT_MIN : share > LIMIT_MAX ? LIMIT_MAX : share;
}

bool netmem_tight(void) { return used > limit / 2; }

/* Reserve or give back a part of the limit */
static bool account(size_t n, bool take)
{
    irq_state_t f = arch_irq_save();
    bool ok = !take || n <= limit - used;
    if (ok) used = take ? used + n : used - n;
    arch_irq_restore(f);
    return ok;
}

void *netmem_alloc(size_t n)
{
    if (n > limit) return NULL;
    size_t all = n + sizeof(union header);
    if (!account(all, true)) return NULL;
    union header *h = malloc(all);
    if (!h) {
        account(all, false);
        return NULL;
    }
    h->size = all;
    return h + 1;
}

void *netmem_calloc(size_t count, size_t size)
{
    if (size && count > (size_t)-1 / size) return NULL;
    void *p = netmem_alloc(count * size);
    if (p) memset(p, 0, count * size);
    return p;
}

void netmem_free(void *p)
{
    if (!p) return;
    union header *h = (union header *)p - 1;
    account(h->size, false);
    free(h);
}
