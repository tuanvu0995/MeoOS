/* winlayers.h - where the picture of each window lies in the composer's window room, when every window is a
 * layer of its own (docs/graphics/gpu-compositor.md, "A layer per window"). Only the arithmetic: it draws nothing and
 * knows nothing about struct win. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define WINLAYERS_MAX 16

struct winlayer {
    int id;                     /* of the window; 0: a free entry */
    int x, y, w, h;             /* the place in the room */
    uint32_t drawn;             /* the caller's key of what the picture shows, 0: nothing yet */
};

/* Forget every place and take the size of the room */
void winlayers_reset(int room_w, int room_h);
struct winlayer *winlayers_find(int id);
/* The place of 'id' for a w x h picture: the one it has, if the size is the same, else a free one. NULL if
 * there is none. Other places never move. */
struct winlayer *winlayers_place(int id, int w, int h);
void winlayers_drop(int id);
/* The entry at index i < WINLAYERS_MAX, NULL if free */
struct winlayer *winlayers_at(int i);
/* Forget every place and place all of 'want' (id, w, h) in a room of this size, the tallest first. False if
 * they do not all fit. */
bool winlayers_pack(const struct winlayer *want, int n, int room_w, int room_h);
/* Would winlayers_pack() succeed? Nothing changes. */
bool winlayers_fits(const struct winlayer *want, int n, int room_w, int room_h);

/* Draw an sw x sh picture over 'dst' as composer.comp draws a layer: placed at x, y, scaled to w x h
 * (bilinear), mixed by 'opacity' (0 to 255) and by the coverage of corners rounded by 'radius', nothing outside
 * 'clip' (x0, y0, x1, y1 in dst, which the caller keeps within dst). The CPU path needs it where it composes
 * over or under a moving window. */
void winlayers_blend(uint32_t *dst, int stride, const int clip[4], const uint32_t *src, int sw, int sh,
                     int x, int y, int w, int h, int opacity, int radius);

/* The CPU's own, cheaper drawing of a moving window, where no composer draws it: the same places and opacity,
 * the nearest source pixel instead of a filtered one. Not for areas that must match the composer's pixels. */
void winlayers_zoom(uint32_t *dst, int stride, const int clip[4], const uint32_t *src, int sw, int sh,
                    int x, int y, int w, int h, int opacity, int radius);
