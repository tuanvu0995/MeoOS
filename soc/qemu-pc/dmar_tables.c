/* dmar_tables.h */
#include "dmar_tables.h"
#include <stdbool.h>
#ifdef CONFIG_IOMMU_QUERY     /* only a build with a driver that asks (soc.mk) */

#define DMAR_STRUCTURES     48u         /* the remapping structures start here */
#define DRHD                0u          /* type: a hardware unit */
#define DRHD_SCOPE          16u         /* its device scope entries start here */
#define DRHD_INCLUDE_ALL    1u
#define SCOPE_ENDPOINT      1u
#define SCOPE_HEADER        6u          /* type, length, reserved, enumeration id, start bus; then the path */

static uint32_t le16(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8; }
static uint64_t le64(const uint8_t *p) { return le16(p) | (uint64_t)le16(p + 2) << 16 | (uint64_t)le16(p + 4) << 32 |
                                                (uint64_t)le16(p + 6) << 48; }

/* Does this unit's scope name the function, directly on the bus (a path of one step)? *bad: a damaged entry */
static bool names(const uint8_t *unit, uint32_t size, uint8_t bus, uint8_t devfn, bool *bad)
{
    for (uint32_t off = DRHD_SCOPE; off < size; ) {
        const uint8_t *e = unit + off;
        if (size - off < SCOPE_HEADER || e[1] < SCOPE_HEADER || e[1] > size - off) { *bad = true; return false; }
        if (e[0] == SCOPE_ENDPOINT && e[1] == SCOPE_HEADER + 2 && e[5] == bus && e[6] == devfn >> 3 && e[7] == (devfn & 7))
            return true;
        off += e[1];
    }
    return false;
}

enum dmar_result dmar_find_unit(uint64_t rsdp, acpi_map_fn map, void *ctx, unsigned segment, uint8_t bus, uint8_t devfn,
                                uint64_t *registers, const char **why)
{
    *registers = 0;
    *why = 0;
    uint32_t len = 0;
    const uint8_t *t = acpi_find_table(rsdp, map, ctx, "DMAR", &len, why);
    if (!t) return *why ? DMAR_UNKNOWN : DMAR_NONE;
    uint64_t named = 0, rest = 0;
    bool bad = len < DMAR_STRUCTURES;
    for (uint32_t off = DMAR_STRUCTURES; !bad && off < len; ) {
        const uint8_t *s = t + off;
        if (len - off < 4) { bad = true; break; }
        uint32_t type = le16(s), size = le16(s + 2);
        if (size < 4 || size > len - off) { bad = true; break; }
        if (type == DRHD) {
            if (size < DRHD_SCOPE) { bad = true; break; }
            if (le16(s + 6) == segment) {
                if (names(s, size, bus, devfn, &bad) && !named) named = le64(s + 8);
                if (s[4] & DRHD_INCLUDE_ALL && !rest) rest = le64(s + 8);
            }
        }
        off += size;
    }
    *registers = named ? named : rest;
    if (bad) *why = "the DMAR table is damaged";
    else if (!*registers) *why = "no unit of the DMAR table covers the device";
    return *why ? DMAR_UNKNOWN : DMAR_UNIT;
}
#endif
