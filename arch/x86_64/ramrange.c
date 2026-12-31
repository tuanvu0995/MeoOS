/* ramrange.h. Built also into the UEFI stage (arch.mk, EARLY_OBJS): nothing here may need an absolute address. */
#include "ramrange.h"

uint64_t ram_add(struct boot_mem *m, uint32_t *n, uint32_t cap, uint64_t base, uint64_t size, uint32_t type)
{
    if (size > UINT64_MAX - base) size = UINT64_MAX - base;
    if (!size) return 0;
    for (uint32_t i = 0; i < *n; i++) {
        if (m[i].type != type || !m[i].size) continue;
        if (m[i].base + m[i].size == base) { m[i].size += size; return 0; }
        if (base + size == m[i].base) { m[i].base = base; m[i].size += size; return 0; }
    }
    uint32_t at = *n;
    for (uint32_t i = 0; i < *n && at == *n; i++)       /* an entry that has been emptied is free */
        if (!m[i].size) at = i;
    if (at == *n && *n < cap) (*n)++;
    else if (at == *n) {
        if (type != BOOT_MEM_USABLE) return 0;
        uint32_t small = cap;
        for (uint32_t i = 0; i < *n; i++) {
            if (m[i].type != BOOT_MEM_USABLE) { at = i; break; }
            if (small == cap || m[i].size < m[small].size) small = i;
        }
        if (at == *n) {
            if (small == cap || m[small].size >= size) return size;
            uint64_t lost = m[small].size;
            m[small] = (struct boot_mem){ base, size, type };
            return lost;
        }
    }
    m[at] = (struct boot_mem){ base, size, type };
    return 0;
}

uint64_t ram_build(struct boot_mem *m, uint32_t *n, uint32_t cap, ram_source_fn source, void *ctx)
{
    struct boot_mem e, x;
    uint64_t lost = 0;
    *n = 0;
    for (uint32_t i = 0; source(ctx, i, &e); i++) {
        if (e.type != BOOT_MEM_USABLE) continue;
        uint64_t a = e.base, end = e.size > UINT64_MAX - e.base ? UINT64_MAX : e.base + e.size;
        while (a < end) {                       /* up to the first excluded range from a, then on behind it */
            uint64_t cut = end, behind = end;
            for (uint32_t k = 0; source(ctx, k, &x); k++) {
                uint64_t xe = x.size > UINT64_MAX - x.base ? UINT64_MAX : x.base + x.size;
                if (x.type == BOOT_MEM_USABLE || !x.size || xe <= a || x.base >= end) continue;
                uint64_t from = x.base > a ? x.base : a;
                if (from < cut || (from == cut && xe > behind)) { cut = from; behind = xe; }
            }
            if (cut > a) lost += ram_add(m, n, cap, a, cut - a, BOOT_MEM_USABLE);
            a = cut < end ? behind : end;
        }
    }
    for (uint32_t i = 0; source(ctx, i, &e); i++)
        if (e.type != BOOT_MEM_USABLE) ram_add(m, n, cap, e.base, e.size, e.type);
    return lost;
}

uint64_t ram_reserve(struct boot_mem *m, uint32_t *n, uint32_t cap, uint64_t base, uint64_t size)
{
    if (size > UINT64_MAX - base) size = UINT64_MAX - base;
    uint64_t end = base + size, lost = 0;
    if (!size) return 0;
    for (uint32_t i = 0; i < *n; i++) {
        uint64_t a = m[i].base, b = a + m[i].size;
        if (m[i].type != BOOT_MEM_USABLE || !m[i].size || end <= a || base >= b) continue;
        /* the larger of what is left stays in this entry, so that a full table costs the smaller one */
        uint64_t front = base > a ? base - a : 0, back = end < b ? b - end : 0;
        if (front >= back) {
            m[i].size = front;
            if (back) lost += ram_add(m, n, cap, end, back, BOOT_MEM_USABLE);
        } else {
            m[i].base = end;
            m[i].size = back;
            if (front) lost += ram_add(m, n, cap, a, front, BOOT_MEM_USABLE);
        }
    }
    return lost;
}

uint64_t ram_clean(struct boot_mem *m, uint32_t *n, uint32_t cap)
{
    uint64_t lost = 0;
    for (uint32_t i = 0; i < *n; i++)
        if (m[i].type != BOOT_MEM_USABLE && m[i].size) lost += ram_reserve(m, n, cap, m[i].base, m[i].size);
    for (uint32_t i = 1; i < *n; i++) {                 /* by base */
        struct boot_mem key = m[i];
        uint32_t j = i;
        for (; j > 0 && m[j - 1].base > key.base; j--) m[j] = m[j - 1];
        m[j] = key;
    }
    uint32_t out = 0;
    for (uint32_t i = 0; i < *n; i++) {
        if (!m[i].size) continue;
        struct boot_mem *last = out ? &m[out - 1] : 0;
        if (last && last->type == m[i].type && m[i].base <= last->base + last->size) {
            uint64_t end = m[i].base + m[i].size;
            if (end > last->base + last->size) last->size = end - last->base;
        } else
            m[out++] = m[i];
    }
    *n = out;
    return lost;
}

unsigned ram_pieces(const struct boot_mem *m, uint32_t n, const struct ram_span *taken, unsigned ntaken,
                    struct ram_span *out, unsigned max, ram_map_fn map, void *ctx, uint64_t *left_out)
{
    unsigned count = 0;
    for (int high = 0; high < 2; high++)
        for (uint32_t i = 0; i < n; i++) {
            if (m[i].type != BOOT_MEM_USABLE) continue;
            uint64_t a = m[i].base > RAM_LOW ? m[i].base : RAM_LOW, stop = m[i].base + m[i].size;
            while (a < stop) {                          /* the pieces between what is taken, lowest first */
                uint64_t b = stop;
                bool inside = false;
                for (unsigned t = 0; t < ntaken; t++) {
                    if (a >= taken[t].lo && a < taken[t].hi) { a = taken[t].hi; inside = true; }
                    else if (taken[t].lo > a && taken[t].lo < b) b = taken[t].lo;
                }
                if (inside) continue;
                uint64_t lo = (a + 0xfff) & ~0xfffull, hi = b & ~0xfffull;
                if (!high) hi = hi < RAM_HIGH ? hi : RAM_HIGH;
                else lo = lo > RAM_HIGH ? lo : RAM_HIGH;
                a = b;
                if (hi <= lo || hi - lo < RAM_PIECE_MIN) continue;
                if (count == max) { *left_out += hi - lo; continue; }
                uint64_t got = map ? map(ctx, lo, hi) : hi;
                got &= ~0xfffull;
                if (got > hi) got = hi;
                if (got < lo || got - lo < RAM_PIECE_MIN) got = lo;
                *left_out += hi - got;
                if (got > lo) out[count++] = (struct ram_span){ lo, got };
            }
        }
    return count;
}
