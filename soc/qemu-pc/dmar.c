/* Is the firmware handing over with DMA remapping (VT-d) already on? MeoOS programs no IOMMU, so then no
 * device can reach memory and USB cannot work. Only reads: the ACPI DMAR table, and of each remapping unit the
 * global status register. And the answer a driver asks for before it hands a device physical addresses
 * (include/iommu.h). Nothing here writes a VT-d register. */
#include "kernel.h"
#include "bootinfo.h"
#include "soc.h"
#include "iommu.h"
#include "dmar_tables.h"

#define GSTS        0x1c
#define GSTS_TES    (1u << 31)          /* translation enabled */
#define GSTS_IRES   (1u << 25)          /* interrupt remapping enabled */

static uint32_t le32(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }

/* An ACPI table with its header's length, mapped, or NULL */
static const uint8_t *table(uint64_t pa)
{
    const uint8_t *h = arch_map_io(pa, 36, IO_CACHED);
    if (!h) return NULL;
    uint32_t len = le32(h + 4);
    return len >= 36 && len <= 0x100000 ? arch_map_io(pa, len, IO_CACHED) : NULL;
}

static const uint8_t *find(uint64_t rsdp_pa, const char *signature)
{
    const uint8_t *rsdp = arch_map_io(rsdp_pa, 36, IO_CACHED);
    if (!rsdp || memcmp(rsdp, "RSD PTR ", 8)) return NULL;
    unsigned entry = rsdp[15] >= 2 && le64(rsdp + 24) ? 8 : 4;          /* XSDT, else RSDT */
    const uint8_t *root = table(entry == 8 ? le64(rsdp + 24) : le32(rsdp + 16));
    if (!root) return NULL;
    for (uint32_t off = 36; off + entry <= le32(root + 4); off += entry) {
        const uint8_t *t = table(entry == 8 ? le64(root + off) : le32(root + off));
        if (t && !memcmp(t, signature, 4)) return t;
    }
    return NULL;
}

#ifdef CONFIG_IOMMU_QUERY
/* ---- iommu_translation() (include/iommu.h): the steps of docs/graphics/intel-gpu-design.md, "DMA remapping" ---- */
#define CAP         0x08
#define CAP_PLMR    (1u << 5)           /* the unit has protected memory regions: low, high */
#define CAP_PHMR    (1u << 6)
#define PMEN        0x64
#define PMEN_EPM    (1u << 31)          /* ... and they are enabled, or still are */
#define PMEN_PRS    (1u << 0)

static const void *map_table(void *ctx, uint64_t phys, size_t n)
{
    (void)ctx;
    return arch_map_io(phys, n, IO_CACHED);
}

static uint32_t reg(const volatile uint8_t *regs, unsigned off) { return *(const volatile uint32_t *)(regs + off); }

enum iommu_state iommu_translation(unsigned segment, uint8_t bus, uint8_t devfn)
{
    uint64_t at;
    const char *why = NULL;
    if (!boot_info.rsdp) return IOMMU_UNKNOWN;          /* no ACPI: not a start by UEFI */
    switch (dmar_find_unit(boot_info.rsdp, map_table, NULL, segment, bus, devfn, &at, &why)) {
    case DMAR_NONE:
        kprintf("[vtd] no DMAR table: %02x:%02x.%u is not translated\n", bus, devfn >> 3, devfn & 7);
        return IOMMU_OFF;
    case DMAR_UNKNOWN:
        kprintf("[vtd] %02x:%02x.%u: cannot tell whether it is translated: %s\n", bus, devfn >> 3, devfn & 7, why);
        return IOMMU_UNKNOWN;
    default:
        break;
    }
    const volatile uint8_t *regs = arch_map_io(at, 0x1000, IO_UNCACHED);
    uint32_t status = regs ? reg(regs, GSTS) : 0, cap = regs ? reg(regs, CAP) : 0;
    if (!regs || status == 0xffffffffu || cap == 0xffffffffu) {
        kprintf("[vtd] the unit at %llx cannot be read\n", (unsigned long long)at);
        return IOMMU_UNKNOWN;
    }
    /* protected regions block DMA with translation off too, and record no fault */
    bool protect = (cap & (CAP_PLMR | CAP_PHMR)) && (reg(regs, PMEN) & (PMEN_EPM | PMEN_PRS));
    bool on = (status & GSTS_TES) || protect;
    kprintf("[vtd] unit at %llx for %02x:%02x.%u: translation %s, protected memory %s\n", (unsigned long long)at, bus,
            devfn >> 3, devfn & 7, status & GSTS_TES ? "on" : "off", protect ? "on" : "off");
    return on ? IOMMU_ON : IOMMU_OFF;
}
#endif

/* Calls fn with the status register of every remapping unit that can be read; false without a DMAR table */
static bool for_each_unit(void (*fn)(uint32_t status, void *ctx), void *ctx)
{
    const uint8_t *t = boot_info.rsdp ? find(boot_info.rsdp, "DMAR") : NULL;
    if (!t) return false;
    uint32_t len = le32(t + 4);
    /* remapping structures follow 48 bytes of header; type 0 describes a unit, its registers at offset 8 */
    for (uint32_t off = 48; off + 4 <= len; ) {
        uint32_t type = t[off] | t[off + 1] << 8, size = t[off + 2] | t[off + 3] << 8;
        if (size < 4 || off + size > len) break;
        if (type == 0 && size >= 16) {
            const volatile uint8_t *regs = arch_map_io(le64(t + off + 8), 0x1000, IO_UNCACHED);
            if (regs) fn(*(const volatile uint32_t *)(regs + GSTS), ctx);
        }
        off += size;
    }
    return true;
}

static void see_remapping(uint32_t status, void *ctx)
{
    if (status & GSTS_IRES) *(bool *)ctx = true;
}

bool dmar_irq_remapping(void)
{
    bool on = false;
    for_each_unit(see_remapping, &on);
    return on;
}

struct unit_count { unsigned units, on; };

static void count_unit(uint32_t status, void *ctx)
{
    struct unit_count *c = ctx;
    c->units++;
    if (status & GSTS_TES) c->on++;
}

void dmar_report(void)
{
    if (!boot_info.rsdp) return;
    struct unit_count c = { 0, 0 };
    if (!for_each_unit(count_unit, &c)) { kprintf("[vtd] no DMAR table: no DMA remapping\n"); return; }
    if (c.on) kprintf("[vtd] WARNING: DMA remapping is ON (%u of %u units): USB will not work. Turn VT-d off in the firmware setup.\n", c.on, c.units);
    else kprintf("[vtd] DMA remapping is off (%u units)\n", c.units);
}
