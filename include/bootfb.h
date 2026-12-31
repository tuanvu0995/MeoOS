/* The framebuffer the firmware or boot loader left on screen (UEFI GOP, Multiboot, ramfb), and how a native
 * display driver takes over from it.
 *
 * 1. The platform returns what the loader reported from platform_boot_fb(). The memory is reserved: it is
 *    never handed to an allocator.
 * 2. The display layer (drivers/display.c) uses it as the first screen, so there is a picture before any
 *    GPU driver runs. It maps the memory write-combining with arch_map_io().
 * 3. A native driver that wants the screen checks 'owner': it may take over only if the framebuffer belongs
 *    to its own PCI device (or owner_valid is false and it can prove it another way). It starts by
 *    inheriting the mode in this structure, then registers itself with the display layer. If its
 *    initialisation fails at any point before that, it changes nothing and the firmware framebuffer stays in
 *    use. After a successful take-over the firmware mapping is no longer drawn to; the memory stays reserved. */
#pragma once
#include <stdint.h>
#include <stdbool.h>

struct boot_fb {
    uint64_t addr;                      /* physical address of the first pixel */
    uint32_t width, height;             /* in pixels */
    uint32_t pitch;                     /* bytes from one line to the next */
    uint8_t  bpp;                       /* bits per pixel: 32 (24 is reported but not drawable) */
    uint8_t  red_shift, green_shift, blue_shift;    /* bit position of each 8-bit channel; XRGB8888 = 16, 8, 0 */
    bool     owner_valid;               /* the loader identified the PCI device that scans it out */
    uint8_t  owner_bus, owner_devfn;    /* as in struct pci_dev */
};

/* NULL when the loader passed no framebuffer */
const struct boot_fb *platform_boot_fb(void);
