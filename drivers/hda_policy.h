/* What the HDA driver is willing to do, as decisions without hardware (tests/host/test_hda.c). */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "driver.h"
#include "iommu.h"

/* Only the controllers the driver has been written and tried for: the target PC's chipset function and the one
 * QEMU emulates, both with the High Definition Audio class. */
extern const struct driver_device hda_devices[2];
bool hda_supported(uint16_t vendor, uint16_t device, uint8_t class, uint8_t subclass);
/* DMA is started only where the device surely reaches memory at its physical addresses */
bool hda_dma_allowed(enum iommu_state state);
