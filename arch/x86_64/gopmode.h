/* Which of the firmware's screen modes to start in (docs/platforms/pc-boot.md, "The screen mode"). Pure functions, used by
 * the UEFI stage (efi.c) and tested on the build host (tests/host/gopmode_test.c). No statics: an image started
 * from a system slot has no memory for them. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

/* With the monitor's size known, nothing above 4K UHD: the desktop draws every pixel with the processor, and no
 * larger screen has been tried. Without it, nothing above Full HD, the commonest monitor: firmware may list modes
 * that the monitor cannot show. */
#define GOP_KNOWN_MAX_W  3840
#define GOP_KNOWN_MAX_H  2160
#define GOP_GUESS_MAX_W  1920
#define GOP_GUESS_MAX_H  1080

struct gop_size { uint32_t width, height; };            /* 0 x 0: not known, or a mode the kernel cannot draw in */

/* The size of a listed mode the kernel can draw in (32-bit pixels, red or blue in the low byte), else 0 x 0.
 * format, the masks and the line length are those of the firmware's mode information. */
struct gop_size gop_usable(uint32_t format, uint32_t red, uint32_t green, uint32_t blue, uint32_t pixels_per_line,
                           uint32_t width, uint32_t height);

/* The preferred timing of an EDID block (the first detailed descriptor). False: not a sound base block, or it
 * does not start with a progressive timing. */
bool gop_edid_size(const uint8_t *edid, uint32_t len, struct gop_size *out);

/* The mode to set, or -1 to keep the current one. modes[i] is the size of mode i, 0 x 0 when it cannot be used;
 * 'edid' is 0 x 0 when the monitor did not say; 'current' is the mode now set (it may be out of range). */
int gop_choose(const struct gop_size *modes, uint32_t n, struct gop_size edid, uint32_t current);
