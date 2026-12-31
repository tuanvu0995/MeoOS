/* The machine's memory ranges as a table: adding, carving out, and listing the pieces the kernel may hand out.
 * No kernel state and no hardware, so that the same code runs in the UEFI stage, in the kernel and on the
 * development computer (tests/host/ramrange_test.c). All addresses and sizes are 64 bits. */
#pragma once
#include <stdint.h>
#include <stdbool.h>

/* Only BOOT_MEM_USABLE ever reaches an allocator. A range that is not listed is treated as reserved. */
enum { BOOT_MEM_USABLE = 1,             /* free RAM (UEFI: conventional, loader and boot-services memory) */
       BOOT_MEM_RESERVED,               /* firmware runtime memory, unusable or unknown types, graphics stolen memory */
       BOOT_MEM_ACPI,                   /* ACPI tables (reclaimable, but the kernel keeps them) */
       BOOT_MEM_ACPI_NVS };             /* firmware state that must survive: never touched */
struct boot_mem { uint64_t base, size; uint32_t type; };

/* A loader's memory map, entry by entry, in any order and with any overlaps: false when there is no i-th. */
typedef bool (*ram_source_fn)(void *ctx, uint32_t i, struct boot_mem *out);
/* Fill the empty table from a loader's map. Every usable range is cut free of everything the map lists as not
 * usable BEFORE it enters the table, so that no range that is dropped for lack of room, at any time, can turn
 * reserved or firmware memory into free memory. Usable ranges come first; what is not usable takes the room
 * that is left. Returns the usable bytes left out. */
uint64_t ram_build(struct boot_mem *m, uint32_t *n, uint32_t cap, ram_source_fn source, void *ctx);
/* Add a range to m[*n], of 'cap' entries, joined to a neighbour of its type where it touches one. In a full
 * table a usable range takes the place of one that is not usable (nothing is ever allocated from those; the
 * usable ranges must already be free of it, as ram_build() leaves them), else of a smaller usable one. Returns the usable bytes that are left out by this call. */
uint64_t ram_add(struct boot_mem *m, uint32_t *n, uint32_t cap, uint64_t base, uint64_t size, uint32_t type);
/* Take [base, base + size) out of the usable ranges. Returns the usable bytes lost beyond that (a full table). */
uint64_t ram_reserve(struct boot_mem *m, uint32_t *n, uint32_t cap, uint64_t base, uint64_t size);
/* Make a table of any order and with any overlaps sorted by base and without overlaps: what is not usable wins,
 * and neighbours of one type are joined. Returns the usable bytes left out. */
uint64_t ram_clean(struct boot_mem *m, uint32_t *n, uint32_t cap);

#define RAM_PIECE_MIN   (1ull << 20)
#define RAM_LOW         0x100000ull             /* nothing below is handed out */
#define RAM_HIGH        0xfff00000ull           /* the split between the pieces below 4 GB and those above */
struct ram_span { uint64_t lo, hi; };
/* Make [lo, hi) usable by the kernel; returns how far it got: hi, or less if it ran out of something */
typedef uint64_t (*ram_map_fn)(void *ctx, uint64_t lo, uint64_t hi);

/* The usable RAM of a clean table outside the 'ntaken' spans, in whole pages: every piece of at least
 * RAM_PIECE_MIN, those below 4 GB first, each in the order of its address, into out[max]. Each piece is given to
 * 'map' (NULL: none); what that could not do, and pieces that found no room in out, are added to *left_out.
 * Returns the number of pieces. */
unsigned ram_pieces(const struct boot_mem *m, uint32_t n, const struct ram_span *taken, unsigned ntaken,
                    struct ram_span *out, unsigned max, ram_map_fn map, void *ctx, uint64_t *left_out);
