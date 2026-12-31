/* Does a device's DMA go through an IOMMU that the firmware left active?
 *
 * MeoOS programs no IOMMU (dma_alloc() in pci.h). A driver that hands a device physical addresses it cannot
 * take back asks first, before its first write to the device, and writes only if the answer is IOMMU_OFF.
 *
 * The PC platform implements this for Intel VT-d from the ACPI DMAR table and the unit that covers the
 * function; every other platform gets the weak default of drivers/iommu.c, which answers IOMMU_UNKNOWN. */
#pragma once
#include <stdint.h>

enum iommu_state {
    IOMMU_OFF,          /* the device reaches memory at its physical addresses */
    IOMMU_ON,           /* it may not: translation is enabled, or memory is protected from DMA */
    IOMMU_UNKNOWN,      /* nothing can tell: treat as IOMMU_ON */
};

/* The state the firmware left for PCI function segment:bus:devfn (devfn = device << 3 | function). It only
 * reads. Task context only. */
enum iommu_state iommu_translation(unsigned segment, uint8_t bus, uint8_t devfn);
