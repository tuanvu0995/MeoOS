/* gfx_atlas.h - the atlases and icon masks of the interface sizes 90, 125 and 150 %, as the image holds them:
 * packed, one block for each size and one for all icon masks (docs/graphics/ui-scale.md). */
#pragma once
#include <stdbool.h>
#include "gfx.h"

/* One face in an unpacked block: where its glyph table and coverage lie, and the fields of struct gfx_font */
struct gfx_packed_face { uint32_t glyphs, bits; uint16_t count; uint8_t ascent, descent, advance; };
struct gfx_packed {
    const uint8_t *data;
    uint32_t packed, raw;                           /* bytes, as stored and unpacked */
    uint32_t sum;                                   /* FNV-1a of the unpacked bytes, for the host test */
    struct gfx_packed_face face[GFX_FONT_COUNT];    /* all zero in the block of icons */
};
extern const struct gfx_packed gfx_packed_fonts[GFX_SCALED_COUNT];
extern const struct gfx_packed gfx_packed_icons;

/* The blocks by number: 0 to 2 the faces of 90, 125 and 150 %, then the icon masks */
#define GFX_ATLAS_BLOCKS (GFX_SCALED_COUNT + 1)
static inline const struct gfx_packed *gfx_atlas_block(int which)
{
    return which < GFX_SCALED_COUNT ? &gfx_packed_fonts[which] : &gfx_packed_icons;
}

/* Unpack block 'which' into out (its 'raw' bytes); false: the packed data is damaged */
bool gfx_atlas_unpack(int which, uint8_t *out);
/* Make the unpacked block at 'data' the one the drawing library draws from: gfx_fonts_scaled, or
 * gfx_icons_scaled. Other tasks may be drawing: the count a reader looks at is written last. */
void gfx_atlas_publish(int which, const uint8_t *data);
