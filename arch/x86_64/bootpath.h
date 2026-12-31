/* How the firmware reached the disk it read the image from, from the EFI device path of the image's partition.
 * A pure function, used by the UEFI stage (efi.c) and tested on the build host (tests/host/bootpath_test.c). */
#pragma once
#include <stddef.h>
#include <stdint.h>

/* One of BOOT_BUS_* (bootinfo.h): BOOT_BUS_INTERNAL only for a path with a SATA or NVMe node and no USB node.
 * Anything else, and a path that is damaged or longer than max, is BOOT_BUS_UNKNOWN. */
uint8_t boot_path_bus(const uint8_t *path, size_t max);
