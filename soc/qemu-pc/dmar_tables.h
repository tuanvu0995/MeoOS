/* Which VT-d unit translates a PCI function's DMA, from the ACPI DMAR table (docs/graphics/intel-gpu-design.md, "DMA
 * remapping"). Pure parsing: no register is touched, so the same code is tested on the development computer
 * (tests/host/dmar_test.c). */
#pragma once
#include <stdint.h>
#include "acpi_tables.h"

enum dmar_result {
    DMAR_NONE,          /* valid ACPI tables with no DMAR table: the machine has no DMA remapping */
    DMAR_UNIT,          /* *registers is the unit that covers the function */
    DMAR_UNKNOWN,       /* nothing can tell; *why says why */
};

/* devfn = device << 3 | function. The unit whose device scope names the function as an endpoint, else the unit of
 * its segment that takes all the rest (INCLUDE_PCI_ALL). */
enum dmar_result dmar_find_unit(uint64_t rsdp, acpi_map_fn map, void *ctx, unsigned segment, uint8_t bus, uint8_t devfn,
                                uint64_t *registers, const char **why);
