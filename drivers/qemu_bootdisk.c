/* QEMU only: the GPT disk GUID of the disk the system counts as started from, given on QEMU's command
 * line the way a UEFI loader passes it on a PC:
 *
 *     -fw_cfg name=opt/c3os/boot-disk-guid,string=<32 hex digits>      (the 16 bytes as stored on disk)
 *
 * It lets the tests run the boot-stick rules of drivers/usb/usb_root.c (only the disk with this GUID is used
 * and written) on machines that are not started by UEFI. fw_cfg is reached through soc.h (fwcfg_select,
 * fwcfg_read8). Called once at start, before multitasking. */
#include "kernel.h"
#include "soc.h"
#include "usb/usb.h"

const uint8_t *qemu_boot_disk_guid(void)
{
    static uint8_t guid[16];
    struct { uint32_t size; uint16_t select, reserved; char name[56]; } e;
    uint8_t count[4];
    int sel = -1;
    fwcfg_select(0x19);                             /* the file directory: a big-endian count, then the entries */
    for (int i = 0; i < 4; i++) count[i] = fwcfg_read8();
    uint32_t n = (uint32_t)count[0] << 24 | (uint32_t)count[1] << 16 | (uint32_t)count[2] << 8 | count[3];
    for (uint32_t i = 0; i < n && i < 256; i++) {
        for (unsigned k = 0; k < sizeof(e); k++) ((uint8_t *)&e)[k] = fwcfg_read8();
        if (!strcmp(e.name, "opt/c3os/boot-disk-guid") && __builtin_bswap32(e.size) == 32) sel = __builtin_bswap16(e.select);
    }
    if (sel < 0) return NULL;
    fwcfg_select((uint16_t)sel);
    for (int i = 0; i < 16; i++) {
        unsigned v = 0;
        for (int k = 0; k < 2; k++) {
            uint8_t c = fwcfg_read8();
            unsigned d = c >= '0' && c <= '9' ? (unsigned)(c - '0') : (c | 0x20) >= 'a' && (c | 0x20) <= 'f' ? (c | 0x20) - 'a' + 10u : 16;
            if (d > 15) return NULL;
            v = v << 4 | d;
        }
        guid[i] = (uint8_t)v;
    }
    return guid;
}
