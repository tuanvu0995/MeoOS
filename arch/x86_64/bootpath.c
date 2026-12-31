/* The bus of the boot disk (bootpath.h) */
#include "bootpath.h"
#include "bootinfo.h"

#define DP_MESSAGING  3         /* node type; its subtypes: */
#define DP_USB        5
#define DP_USB_CLASS  15
#define DP_USB_WWID   16
#define DP_SATA       18
#define DP_NVME       23
#define DP_END_TYPE   0x7f

uint8_t boot_path_bus(const uint8_t *path, size_t max)
{
    int internal = 0;
    for (size_t at = 0; path && at + 4 <= max; ) {
        const uint8_t *n = path + at;
        size_t len = (size_t)n[2] | (size_t)n[3] << 8;
        if (n[0] == DP_END_TYPE) return internal ? BOOT_BUS_INTERNAL : BOOT_BUS_UNKNOWN;
        if (len < 4) break;
        if (n[0] == DP_MESSAGING) {
            if (n[1] == DP_USB || n[1] == DP_USB_CLASS || n[1] == DP_USB_WWID) return BOOT_BUS_UNKNOWN;
            if (n[1] == DP_SATA || n[1] == DP_NVME) internal = 1;
        }
        at += len;
    }
    return BOOT_BUS_UNKNOWN;
}
