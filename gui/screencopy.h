/* screencopy.h - two things for putting a picture on a screen that keeps more than one buffer (include/display.h,
 * buffer_age) or that is fed from scattered pages (the GPU composer's buffer). Pure logic: gui/screencopy.c also
 * builds on the host (tests/host/screencopy_test.c). */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "display.h"

#define DH_FRAMES 4             /* presents remembered */
#define DH_RECTS  8             /* rectangles of one; more are kept as the box around them */

/* What the last presents changed, newest at 'head'. All zeroes: nothing presented yet. */
struct damage_history {
    struct { int n; struct display_rect r[DH_RECTS]; } frame[DH_FRAMES];
    int head, count;
};

/* A present went out: these rectangles of it were new */
void dh_record(struct damage_history *h, const struct display_rect *r, int n);
/* What a buffer of this age (display.h) misses besides the frame at hand: written to 'out' (room for
 * DH_FRAMES * DH_RECTS), the count; -1: the whole screen (age 0, or older than what is remembered). */
int  dh_replay(const struct damage_history *h, uint32_t age, struct display_rect *out);

/* The rectangles to hand a display whose next buffer has this age: the frame's n and those of the presents the
 * buffer missed, or 'screen' alone where that is not known (and when n is over max). out has room for
 * max + DH_FRAMES * DH_RECTS; max is at least 1. Returns the count. Whoever presents to such a display, in
 * whatever mode, passes its rectangles through here or draw_begin()'s age through dh_replay(). */
int  dh_with_missed(const struct damage_history *h, uint32_t age, const struct display_rect *r, int n, int max,
                    struct display_rect screen, struct display_rect *out);

/* The kernel address of the page of the source at byte 'off' (a multiple of 4096), or NULL */
typedef const void *(*screen_page_fn)(void *ctx, uint64_t off);
/* Copy rectangles of a w x h picture of 'src_size' bytes, w * 4 bytes a row, that lies in pages which need not
 * be contiguous, into 'dst' (dst_pitch bytes a row). The rectangles are clipped to the picture. 'dst' is only
 * written. False, with part of it copied: the source is too small or a page is missing. */
bool screen_copy_pages(void *dst, int dst_pitch, screen_page_fn page, void *ctx, uint64_t src_size, int w, int h,
                       const struct display_rect *r, int n);
