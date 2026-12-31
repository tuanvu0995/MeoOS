/* Which of the firmware's screen modes to start in (gopmode.h) */
#include "gopmode.h"

struct gop_size gop_usable(uint32_t format, uint32_t red, uint32_t green, uint32_t blue, uint32_t pixels_per_line,
                           uint32_t width, uint32_t height)
{
    struct gop_size none = { 0, 0 }, size = { width, height };
    bool masks = format == 2 && green == 0xff00u &&
                 ((red == 0xffu && blue == 0xff0000u) || (red == 0xff0000u && blue == 0xffu));
    return (format < 2 || masks) && pixels_per_line >= width ? size : none;
}

bool gop_edid_size(const uint8_t *edid, uint32_t len, struct gop_size *out)
{
    out->width = out->height = 0;
    if (!edid || len < 128 || edid[0] || edid[7]) return false;
    for (unsigned i = 1; i < 7; i++) if (edid[i] != 0xff) return false;
    uint8_t sum = 0;
    for (unsigned i = 0; i < 128; i++) sum = (uint8_t)(sum + edid[i]);
    if (sum) return false;
    const uint8_t *t = edid + 54;                       /* a pixel clock of 0: a text descriptor, not a timing */
    if ((!t[0] && !t[1]) || (t[17] & 0x80)) return false;                                   /* bit 7: interlaced */
    uint32_t w = t[2] | (uint32_t)(t[4] & 0xf0) << 4, h = t[5] | (uint32_t)(t[7] & 0xf0) << 4;
    if (!w || !h) return false;
    out->width = w;
    out->height = h;
    return true;
}

/* The largest mode inside w x h; the current one wins among equals. -1: none. */
static int largest(const struct gop_size *modes, uint32_t n, uint32_t w, uint32_t h, uint32_t current)
{
    int best = -1;
    uint64_t area = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (!modes[i].width || !modes[i].height || modes[i].width > w || modes[i].height > h) continue;
        uint64_t a = (uint64_t)modes[i].width * modes[i].height;
        if (a > area || (a == area && i == current)) {
            best = (int)i;
            area = a;
        }
    }
    return best;
}

int gop_choose(const struct gop_size *modes, uint32_t n, struct gop_size edid, uint32_t current)
{
    bool known = edid.width && edid.height;
    uint32_t w = known ? edid.width : GOP_GUESS_MAX_W, h = known ? edid.height : GOP_GUESS_MAX_H;
    if (w > GOP_KNOWN_MAX_W) w = GOP_KNOWN_MAX_W;
    if (h > GOP_KNOWN_MAX_H) h = GOP_KNOWN_MAX_H;
    int best = largest(modes, n, w, h, current);        /* the monitor's own size, when it is listed, is this one */
    if (best < 0 || (uint32_t)best == current) return -1;
    /* Without the monitor's word, only a larger picture is a reason to change what the firmware set */
    if (!known && current < n && modes[current].width &&
        (uint64_t)modes[current].width * modes[current].height >= (uint64_t)modes[best].width * modes[best].height)
        return -1;
    return best;
}
