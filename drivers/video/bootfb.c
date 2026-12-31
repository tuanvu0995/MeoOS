/* The firmware's framebuffer (UEFI GOP, Multiboot) as a display: include/bootfb.h behind include/display.h.
 * Built by platforms whose boot loader hands a framebuffer over (SOC_SRCS). It works on any GPU the firmware
 * can drive, without vsync or a hardware cursor; a native driver (drivers/intel/) replaces it when it can. */
#include "kernel.h"
#include "hal.h"
#include "bootfb.h"
#include "display.h"

/* A platform may stand between this backend and the screen (a PC shows its boot log first): the returned
 * display is used in place of the one given. */
__attribute__((weak)) const struct display *platform_screen_gate(const struct display *d);

const struct display *bootfb_display_open(void)
{
    const struct boot_fb *b = platform_boot_fb();
    if (!b || !b->addr) return NULL;
    struct display_fb_info fb = { .width = (int)b->width, .height = (int)b->height, .pitch = (int)b->pitch };
    if (b->bpp == 32 && b->red_shift == 16 && b->green_shift == 8 && b->blue_shift == 0) fb.format = DISPLAY_XRGB8888;
    else if (b->bpp == 32 && b->red_shift == 0 && b->green_shift == 8 && b->blue_shift == 16) fb.format = DISPLAY_XBGR8888;
    else {
        kprintf("[display] boot framebuffer has an unsupported pixel format (%d bits, red at bit %d)\n", b->bpp, b->red_shift);
        return NULL;
    }
    fb.base = arch_map_io(b->addr, (size_t)b->pitch * b->height, IO_WRITE_COMBINE);
    if (!fb.base) {
        kprintf("[display] cannot map the boot framebuffer at 0x%llx\n", (unsigned long long)b->addr);
        return NULL;
    }
    const struct display *d = display_fb_open(&fb, "boot framebuffer");
    return d && platform_screen_gate ? platform_screen_gate(d) : d;
}
