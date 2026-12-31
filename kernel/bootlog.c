/* The kernel's side of the boot log (include/bootlog.h) */
#include "kernel.h"
#include "bootlog.h"

#define OWN_SIZE (16u * 1024)

static uint8_t own[OWN_SIZE] __attribute__((aligned(64)));
static struct bootlog_hdr *area;            /* NULL until the first byte or bootlog_attach() */
static bool at_line_start = true;
static uint64_t flushed;

void bootlog_attach(void *p)
{
    irq_state_t f = arch_irq_save();
    area = p;
    flushed = area->written;
    at_line_start = true;
    arch_irq_restore(f);
}

/* The lines finished since the last call, and the header that says so, go to RAM */
static void flush(void)
{
    const char *ring = (const char *)area + sizeof(*area);
    uint64_t n = area->written - flushed;
    if (n > area->capacity) n = area->capacity;
    size_t at = (size_t)((area->written - n) % area->capacity);
    size_t first = n < area->capacity - at ? (size_t)n : area->capacity - at;
    bootlog_area_flush(ring + at, first);
    bootlog_area_flush(ring, (size_t)n - first);
    bootlog_area_flush(area, sizeof(*area));
    flushed = area->written;
}

/* Interrupts off */
static void put(char c)
{
    if (!area) {
        bootlog_area_init(own, sizeof(own));
        area = (struct bootlog_hdr *)own;
    }
    if (at_line_start) {
        char stamp[24];
        uint32_t ms = klog_time_ms();
        int n = ksnprintf(stamp, sizeof(stamp), "[%5u.%03u] ", (unsigned)(ms / 1000), (unsigned)(ms % 1000));
        for (int i = 0; i < n; i++) bootlog_area_putc(area, stamp[i]);
        at_line_start = false;
    }
    bootlog_area_putc(area, c);
    if (c == '\n') {
        at_line_start = true;
        flush();
    }
}

void bootlog_putc(char c)
{
    irq_state_t f = arch_irq_save();
    put(c);
    arch_irq_restore(f);
}

void bootlog_write(const char *text, size_t n)
{
    irq_state_t f = arch_irq_save();
    while (n--) put(*text++);
    arch_irq_restore(f);
}

size_t bootlog_read(uint64_t *pos, char *out, size_t max, uint64_t *lost)
{
    const struct bootlog_hdr *h = __atomic_load_n(&area, __ATOMIC_ACQUIRE);
    if (!h) return 0;
    const char *ring = (const char *)h + sizeof(*h);
    for (;;) {
        uint64_t w = __atomic_load_n(&h->written, __ATOMIC_ACQUIRE);
        /* one byte fewer than the ring holds: the oldest may be being overwritten right now */
        uint64_t oldest = w >= h->capacity ? w - h->capacity + 1 : 0;
        if (*pos < oldest) { *lost += oldest - *pos; *pos = oldest; }
        if (*pos >= w) return 0;
        size_t n = w - *pos < max ? (size_t)(w - *pos) : max;
        for (size_t i = 0; i < n; i++) out[i] = ring[(*pos + i) % h->capacity];
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        w = __atomic_load_n(&h->written, __ATOMIC_RELAXED);
        if (w < h->capacity || *pos >= w - h->capacity + 1) {       /* nothing overwrote what was copied */
            *pos += n;
            return n;
        }
    }
}
