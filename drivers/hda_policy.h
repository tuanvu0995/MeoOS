/* What the HDA driver is willing to do, as decisions without hardware (tests/host/test_hda.c). */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "driver.h"
#include "iommu.h"

/* Only the controllers the driver has been written and tried for: the target PC's and the MacBook Pro 2015's
 * chipset functions and the one QEMU emulates, all with the High Definition Audio class. */
#define HDA_DEVICES 3
extern const struct driver_device hda_devices[HDA_DEVICES];
bool hda_supported(uint16_t vendor, uint16_t device, uint8_t class, uint8_t subclass);
/* DMA is started only where the device surely reaches memory at its physical addresses */
bool hda_dma_allowed(enum iommu_state state);
