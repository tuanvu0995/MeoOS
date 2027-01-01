/* ggtt.h. The forcewake sequence follows intel_uncore.c of Linux i915 v6.12 (NOTICE.md). */
#include <string.h>
#include "ggtt.h"
#include "engine_regs.h"
#include "igd_regs.h"

#define FW_TIMEOUT_US   50000
#define MASKED_ON(bit)  ((uint32_t)(bit) << 16 | (bit))
#define MASKED_OFF(bit) ((uint32_t)(bit) << 16)

_Static_assert(GGTT_FENCES == EL_FENCES, "GGTT_FENCES");

#define GFX_FLSH_CNTL   0x101008u

uint64_t ggtt_read(const struct ggtt_io *io, uint32_t entry)
{
    uint64_t low = io->rd(io->ctx, GGTT_REG(entry));
    return low | (uint64_t)io->rd(io->ctx, GGTT_REG(entry) + 4) << 32;
}

void ggtt_write(const struct ggtt_io *io, uint32_t entry, uint64_t pte)
{
    if (pte & GGTT_PTE_PRESENT) {
        if (io->rd(io->ctx, GGTT_REG(entry)) & GGTT_PTE_PRESENT) io->wr(io->ctx, GGTT_REG(entry), 0);
        io->wr(io->ctx, GGTT_REG(entry) + 4, (uint32_t)(pte >> 32));
        io->wr(io->ctx, GGTT_REG(entry), (uint32_t)pte);
    } else {
        io->wr(io->ctx, GGTT_REG(entry), (uint32_t)pte);
        io->wr(io->ctx, GGTT_REG(entry) + 4, (uint32_t)(pte >> 32));
    }
}

bool ggtt_pte_real(const struct ggtt_io *io, uint64_t pte)
{
    return (pte & GGTT_PTE_PRESENT) && !(pte & GGTT_PTE_HIGH) && (pte & GGTT_PTE_ADDRESS) < io->ram_top;
}

uint32_t ggtt_firmware_block(const struct ggtt_io *io, uint32_t max)
{
    uint64_t first = ggtt_read(io, 0);
    if (!ggtt_pte_real(io, first)) return 0;
    uint32_t n = 1;
    while (n < max && ggtt_read(io, n) == first + (uint64_t)n * GGTT_PAGE) n++;
    return n;
}

bool ggtt_range_clean(const struct ggtt_io *io, uint32_t from, uint32_t n)
{
    for (uint32_t i = from; i < from + n; i++)
        if (ggtt_pte_real(io, ggtt_read(io, i))) return false;
    return true;
}

bool ggtt_map_page(const struct ggtt_io *io, uint32_t entry, uint64_t phys)
{
    uint64_t pte = phys | GGTT_PTE_PRESENT;
    ggtt_write(io, entry, pte);
    return ggtt_read(io, entry) == pte;
}

bool ggtt_clear(const struct ggtt_io *io, uint32_t from, uint32_t n)
{
    bool took = true;
    for (uint32_t i = from; i < from + n; i++) {
        ggtt_write(io, i, 0);
        took &= !ggtt_read(io, i);
    }
    return took;
}

void ggtt_flush(const struct ggtt_io *io) { io->wr(io->ctx, GFX_FLSH_CNTL, 1); }

/* ---- what the display reads ---- */

uint64_t ggtt_plane_bytes(uint32_t ctl, uint32_t size, uint32_t stride)
{
    uint32_t tile = ctl & IGD_PLANE_TILE_MASK;
    uint32_t unit = !tile ? 64 : tile == IGD_PLANE_TILE_X ? 512 : 128;          /* of the stride */
    uint32_t rows = !tile ? 1 : tile == IGD_PLANE_TILE_X ? 8 : 32;              /* of a tile */
    uint32_t height = (size >> 16 & 0x1fff) + 1;
    return (uint64_t)(stride & IGD_PLANE_STRIDE_MASK) * unit * ((height + rows - 1) / rows * rows);
}

uint32_t ggtt_cursor_bytes(uint32_t ctl)
{
    switch (ctl & IGD_CUR_MODE_MASK) {
    case IGD_CUR_MODE_OFF:      return 0;
    case IGD_CUR_MODE_64_ARGB:  return 64 * 64 * 4;
    default:                    return IGD_CUR_MAX_BYTES;          /* a mode this driver does not set */
    }
}

/* ---- what else points into the table ---- */

/* Poll until (register & mask) == want, bounded by the clock. A register that reads all ones never matches. */
static bool wait_reg(const struct ggtt_io *io, uint32_t reg, uint32_t mask, uint32_t want)
{
    uint64_t end = io->time_us(io->ctx) + FW_TIMEOUT_US;
    for (;;) {
        uint32_t v = io->rd(io->ctx, reg);
        if (v != 0xffffffffu && (v & mask) == want) return true;
        if (io->time_us(io->ctx) >= end) return false;
        io->delay_us(io->ctx, 1);
    }
}

static bool forcewake(const struct ggtt_io *io, uint32_t req, uint32_t ack, bool on, bool fallback)
{
    uint32_t want = on ? EL_FW_KERNEL : 0;
    io->wr(io->ctx, req, on ? MASKED_ON(EL_FW_KERNEL) : MASKED_OFF(EL_FW_KERNEL));
    if (wait_reg(io, ack, EL_FW_KERNEL, want)) return true;
    if (!fallback) return false;
    /* a lost acknowledge: toggle the fallback bit and look again (i915, fw_domain_wait_ack_with_fallback) */
    for (uint32_t pass = 1; pass < 10; pass++) {
        wait_reg(io, ack, EL_FW_FALLBACK, 0);
        io->wr(io->ctx, req, MASKED_ON(EL_FW_FALLBACK));
        io->delay_us(io->ctx, 10 * pass);
        wait_reg(io, ack, EL_FW_FALLBACK, EL_FW_FALLBACK);
        uint32_t v = io->rd(io->ctx, ack);
        io->wr(io->ctx, req, MASKED_OFF(EL_FW_FALLBACK));
        if (v != 0xffffffffu && (v & EL_FW_KERNEL) == want) return true;
    }
    return false;
}

bool ggtt_forcewake(const struct ggtt_io *io, uint32_t req, uint32_t ack, bool on)
{
    return forcewake(io, req, ack, on, true);
}

bool ggtt_forcewake_as(const struct ggtt_io *io, const struct ggtt_layout *l, uint32_t req, uint32_t ack, bool on)
{
    return forcewake(io, req, ack, on, l->fw_fallback);
}

bool ggtt_engine_unused(const struct ggtt_io *io, uint32_t base)
{
    uint32_t ctl = io->rd(io->ctx, base + EL_CTL), head = io->rd(io->ctx, base + EL_HEAD);
    uint32_t tail = io->rd(io->ctx, base + EL_TAIL);
    return ctl != 0xffffffffu && !(ctl & 1) && (head & 0x1ffffc) == (tail & 0x1ffff8);
}

/* A domain that somebody holds already: releasing it would put their GPU to sleep */
static bool held(const struct ggtt_io *io, uint32_t ack)
{
    uint32_t v = io->rd(io->ctx, ack);
    return v == 0xffffffffu || (v & (EL_FW_KERNEL | EL_FW_FALLBACK));
}

/* The pointers of one engine. One that must be idle is looked at with its own forcewake domain, if it has one, taken
 * for the look and given back. False: it is in use, or cannot be looked at. */
static bool engine_look(const struct ggtt_io *io, const struct ggtt_layout *l, const struct ggtt_engine *en, uint32_t at[3])
{
    bool own = en->fw_req != 0;
    if (own && held(io, en->fw_ack)) return false;
    bool ok = !own || ggtt_forcewake_as(io, l, en->fw_req, en->fw_ack, true);
    if (ok) {
        if (en->must_be_idle) ok = ggtt_engine_unused(io, en->base);
        uint32_t ccid = io->rd(io->ctx, en->base + EL_CCID);
        at[0] = io->rd(io->ctx, en->base + EL_HWS_PGA);
        at[1] = io->rd(io->ctx, en->base + EL_START);
        at[2] = ccid & 1 ? ccid : 0;
    }
    if (own) ok = ggtt_forcewake_as(io, l, en->fw_req, en->fw_ack, false) && ok;
    return ok;
}

bool ggtt_pointers_read(const struct ggtt_io *io, const struct ggtt_layout *l, struct ggtt_pointers *p)
{
    memset(p, 0, sizeof(*p));
    for (unsigned i = 0; i < l->engines; i++)
        if (!engine_look(io, l, &l->engine[i], &p->at[3 * i])) return false;
    for (int n = 0; n < GGTT_FENCES; n++) {
        uint32_t lo = io->rd(io->ctx, EL_FENCE_LO(n));
        if (!(lo & 1)) continue;
        p->fence[n][0] = lo & ~(GGTT_PAGE - 1);
        p->fence[n][1] = (uint64_t)(io->rd(io->ctx, EL_FENCE_HI(n)) & ~(GGTT_PAGE - 1)) + GGTT_PAGE;
    }
    return true;
}

bool ggtt_pointers_look(const struct ggtt_io *io, const struct ggtt_layout *l, struct ggtt_pointers *p)
{
    unsigned domains = l->fw_req[1] ? 2 : 1;
    if (!io->time_us || !io->delay_us) return false;
    for (unsigned d = 0; d < domains; d++)
        if (held(io, l->fw_ack[d])) return false;
    bool first = ggtt_forcewake_as(io, l, l->fw_req[0], l->fw_ack[0], true);
    bool second = first && (domains < 2 || ggtt_forcewake_as(io, l, l->fw_req[1], l->fw_ack[1], true));
    bool ok = second && ggtt_pointers_read(io, l, p);
    /* what was asked for is given back, also when it did not wake */
    if (first && domains == 2) ok &= ggtt_forcewake_as(io, l, l->fw_req[1], l->fw_ack[1], false);
    ok &= ggtt_forcewake_as(io, l, l->fw_req[0], l->fw_ack[0], false);
    return ok;
}

bool ggtt_pointed_into(const struct ggtt_pointers *p, uint64_t from, uint64_t to)
{
    for (int i = 0; i < GGTT_ENGINE_POINTERS; i++) {
        uint32_t at = p->at[i] & ~(GGTT_PAGE - 1);
        if (at && at >= from && at < to) return true;
    }
    for (int n = 0; n < GGTT_FENCES; n++)
        if (p->fence[n][1] && p->fence[n][0] < to && from < p->fence[n][1]) return true;
    return false;
}
