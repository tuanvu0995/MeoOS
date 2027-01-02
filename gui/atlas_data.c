/* atlas_data.c - the packed atlases of the interface sizes and how they become the drawing library's tables
 * (include/gfx_atlas.h, docs/graphics/ui-scale.md). Kernel only, and not in the font section: programs see the unpacked
 * blocks (proc/atlas.c). The host test builds it too. */
#include "gfx_atlas.h"
#include "lzunpack.h"

_Static_assert(sizeof(struct gfx_glyph) == 12, "tools/genfont.py writes the glyph tables of the blocks this way");

#include "gfx_fontdata_scaled.inc"
#include "gfx_icondata_scaled.inc"

/* The drawing library's tables of the other sizes: empty until a size is unpacked */
struct gfx_font gfx_fonts_scaled[GFX_SCALED_COUNT][GFX_FONT_COUNT];
const uint8_t *gfx_icons_scaled;

bool gfx_atlas_unpack(int which, uint8_t *out)
{
    const struct gfx_packed *p = gfx_atlas_block(which);
    return lz_unpack(p->data, p->packed, out, p->raw);
}

void gfx_atlas_publish(int which, const uint8_t *data)
{
    if (which == GFX_SCALED_COUNT) { __atomic_store_n(&gfx_icons_scaled, data, __ATOMIC_RELEASE); return; }
    for (int i = 0; i < GFX_FONT_COUNT; i++) {
        const struct gfx_packed_face *f = &gfx_packed_fonts[which].face[i];
        struct gfx_font *o = &gfx_fonts_scaled[which][i];
        o->glyphs = (const struct gfx_glyph *)(data + f->glyphs);
        o->bits = data + f->bits;
        o->ascent = f->ascent; o->descent = f->descent; o->advance = f->advance;
        if (i) o->count = f->count;
    }
    __atomic_store_n(&gfx_fonts_scaled[which][0].count, gfx_packed_fonts[which].face[0].count, __ATOMIC_RELEASE);
}
