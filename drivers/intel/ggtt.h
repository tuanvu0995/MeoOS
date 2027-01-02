/* The one rule for taking a part of the global GTT, shared by the display side (igd.c) and the render side
 * (docs/graphics/intel-gpu-design.md, "Global GTT").
 *
 * The firmware maps one block from entry 0 on. Above it the table of the tested PC holds noise: entries that the
 * firmware never wrote, many with the present bit set. So a range is not chosen by "not present". Each entry of it,
 * guards included, is looked at by itself: either not present, or unable to be a mapping anybody made (bits above
 * the address field, or an address where there is no memory). What is taken is then written whole, with our own
 * pages or our scratch page, read back, and cleared when it is given up.
 *
 * Nor may anything point into it: the engines' status page, ring and context registers and the fence registers are
 * read with their forcewake held, which is the one thing here that writes outside the table. The display's own
 * surface registers are each side's to check.
 *
 * Nothing here is locked. The table is reached through struct ggtt_io only. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define GGTT_PAGE           4096u
#define GGTT_REG_BASE       0x800000u           /* of the entries inside BAR0 */
#define GGTT_REG(entry)     (GGTT_REG_BASE + 8u * (entry))
#define GGTT_PTE_PRESENT    1ull
#define GGTT_PTE_ADDRESS    0x00003ffffffff000ull   /* bits 45:12 */
#define GGTT_PTE_HIGH       0xffffc00000000000ull   /* above the address: never set in a real entry */
/* Who may take what. The display takes its buffers below this entry (it draws through the aperture), the render
 * side from it upwards. */
#define GGTT_RENDER_ENTRY   0x20000u            /* 512 MB */
#define GGTT_DISPLAY_GAP    0x400u              /* the display stays this far above the firmware's block */
#define GGTT_GUARD          8u                  /* entries of a scratch page around and between what is mapped */

struct ggtt_io {
    void *ctx;
    uint32_t (*rd)(void *ctx, uint32_t reg);            /* an offset in BAR0 */
    void (*wr)(void *ctx, uint32_t reg, uint32_t v);
    uint64_t ram_top;                                   /* no memory, stolen included, lies at or above it */
    /* a clock and a busy wait, for the forcewake waits */
    uint64_t (*time_us)(void *ctx);
    void (*delay_us)(void *ctx, uint32_t us);
};

#define GGTT_ENGINES            5                   /* at most, of one generation */
#define GGTT_ENGINE_POINTERS    (3 * GGTT_ENGINES)  /* status page, ring start and context of each */
#define GGTT_FENCES             32

/* Where a generation keeps what may point into the table (its own file fills it: EL_GGTT_LAYOUT of engine_regs.h for
 * Gen12, IGD8_GGTT_LAYOUT of igd_gen8_regs.h for Gen8). The fences are at the same place on both. */
struct ggtt_engine {
    uint32_t base;                                  /* of the engine's registers */
    uint32_t fw_req, fw_ack;                        /* a forcewake domain of its own, or 0: in the main ones */
    bool must_be_idle;                              /* nobody may have set it up: the display side never drives it */
};
struct ggtt_layout {
    uint32_t fw_req[2], fw_ack[2];                  /* the main domains, held for the look; [1] 0: only one */
    bool fw_fallback;                               /* a lost acknowledge is retried with the fallback bit (Gen9+) */
    uint8_t engines;
    struct ggtt_engine engine[GGTT_ENGINES];
};

struct ggtt_pointers {
    uint32_t at[GGTT_ENGINE_POINTERS];              /* 0: none */
    uint64_t fence[GGTT_FENCES][2];                 /* [first byte, end); both 0: unused */
};

/* Take or give back one forcewake domain (its request and acknowledge registers). False: no acknowledge.
 * ggtt_forcewake() retries a lost acknowledge with the fallback bit, as Gen12 wants; ggtt_forcewake_as() as the
 * layout says. */
bool ggtt_forcewake(const struct ggtt_io *io, uint32_t req, uint32_t ack, bool on);
bool ggtt_forcewake_as(const struct ggtt_io *io, const struct ggtt_layout *l, uint32_t req, uint32_t ack, bool on);
/* Has nobody set up the engine at 'base' to run anything? Its forcewake is held. */
bool ggtt_engine_unused(const struct ggtt_io *io, uint32_t base);
/* What the engines and fences point at; the main domains are held by the caller, an engine's own domain is taken
 * and given back. False: an engine that must be idle is in use or cannot be looked at. */
bool ggtt_pointers_read(const struct ggtt_io *io, const struct ggtt_layout *l, struct ggtt_pointers *p);
/* The same for a caller that holds no forcewake. False also when somebody else holds a main domain. */
bool ggtt_pointers_look(const struct ggtt_io *io, const struct ggtt_layout *l, struct ggtt_pointers *p);
/* Does an engine register or a fence point into [from, to) of the global GTT, in bytes? */
bool ggtt_pointed_into(const struct ggtt_pointers *p, uint64_t from, uint64_t to);

uint64_t ggtt_read(const struct ggtt_io *io, uint32_t entry);
/* An entry is two writes: the half with the present bit is the last one to appear and the first to go. One that is
 * present is cleared first, so that no mixture of the old and the new one is ever valid. */
void ggtt_write(const struct ggtt_io *io, uint32_t entry, uint64_t pte);
/* Could this be a mapping somebody made? Errs towards yes. */
bool ggtt_pte_real(const struct ggtt_io *io, uint64_t pte);
/* The entries from 0 on that map one piece of memory in order: the firmware's block. 0: entry 0 is no mapping. */
uint32_t ggtt_firmware_block(const struct ggtt_io *io, uint32_t max);
/* May [from, from + n) be taken? Reads only. */
bool ggtt_range_clean(const struct ggtt_io *io, uint32_t from, uint32_t n);
/* Map one page; false: the entry does not read back as written */
bool ggtt_map_page(const struct ggtt_io *io, uint32_t entry, uint64_t phys);
/* Make [from, from + n) not present; false: an entry does not read back so */
bool ggtt_clear(const struct ggtt_io *io, uint32_t from, uint32_t n);
/* What the display engine reads through the table, from a surface's address on: the one measure for the display side
 * and the render side. Of a plane, from its control, size and stride registers: the lines as programmed (whole tile
 * rows where it is tiled), never more, since a buffer is mapped to its size. Of a cursor, from its control register. */
uint64_t ggtt_plane_bytes(uint32_t ctl, uint32_t size, uint32_t stride);
uint32_t ggtt_cursor_bytes(uint32_t ctl);
/* The GPU's translation cache forgets what it read from the table */
void ggtt_flush(const struct ggtt_io *io);
