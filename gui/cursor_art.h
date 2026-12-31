/* cursor_art.h - the pictures of the pointer shapes, generated into gui/cursor_art.c by tools/pointers/gen.py. */
#pragma once
#include <stdint.h>
#include "win.h"

#define CURSOR_MAX 64               /* the largest side of a pointer picture, the limit of a hardware cursor */

struct cursor_art {
    uint8_t w, h;                   /* of one frame */
    uint8_t hot_x, hot_y;           /* the pixel that points */
    uint8_t frames;                 /* 1, or the pictures of a turning spinner */
    const uint32_t *px;             /* frames x w x h pixels, 0xAARRGGBB, not premultiplied, shadow included */
};

extern const struct cursor_art cursor_arts[WIN_CURSOR_COUNT];
extern const struct cursor_art cursor_art_large;    /* the arrow that shaking the pointer shows */
