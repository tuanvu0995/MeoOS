/* The one rule for taking a part of the global GTT, shared by the display side (igd.c) and the render side
 * (docs/intel-gpu-design.md, "Global GTT").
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

#define GGTT_ENGINE_POINTERS    12                  /* status page, ring start and context of 4 engines */
#define GGTT_FENCES             32

struct ggtt_pointers {
    uint32_t at[GGTT_ENGINE_POINTERS];              /* 0: none */
    uint64_t fence[GGTT_FENCES][2];                 /* [first byte, end); both 0: unused */
};

/* Take or give back one forcewake domain (its request and acknowledge registers). False: no acknowledge. */
bool ggtt_forcewake(const struct ggtt_io *io, uint32_t req, uint32_t ack, bool on);
/* Has nobody set up the engine at 'base' to run anything? Its forcewake is held. */
bool ggtt_engine_unused(const struct ggtt_io *io, uint32_t base);
/* What the engines and fences point at; the GT and render domains are held by the caller, those of the video
 * engines are taken and given back. False: a video engine is in use or cannot be looked at. */
bool ggtt_pointers_read(const struct ggtt_io *io, struct ggtt_pointers *p);
/* The same for a caller that holds no forcewake. False also when somebody else holds the GT or render domain. */
bool ggtt_pointers_look(const struct ggtt_io *io, struct ggtt_pointers *p);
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
