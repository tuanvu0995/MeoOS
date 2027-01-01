/* See hda_policy.h. */
#include "hda_policy.h"

const struct driver_device hda_devices[HDA_DEVICES] = {
    DEVICE_PCI(0x8086, 0x43c8),     /* the target PC (MSI MAG B560 TORPEDO) */
    DEVICE_PCI(0x8086, 0x293e),     /* QEMU's ich9-intel-hda */
    DEVICE_PCI(0x8086, 0x9ca0),     /* Broadwell-U chipset: MacBook Pro 13" Early 2015 (codec CS4208) */
};

bool hda_supported(uint16_t vendor, uint16_t device, uint8_t class, uint8_t subclass)
{
    const struct driver_device have = { .bus = DEVICE_BUS_PCI, .vendor = vendor, .device = device };
    if (class != 0x04 || subclass != 0x03) return false;
    for (unsigned i = 0; i < HDA_DEVICES; i++)
        if (device_matches(&hda_devices[i], &have)) return true;
    return false;
}

bool hda_dma_allowed(enum iommu_state state) { return state == IOMMU_OFF; }
