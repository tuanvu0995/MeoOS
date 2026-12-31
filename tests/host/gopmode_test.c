/* The choice of the screen mode (arch/x86_64/gopmode.c): the monitor's preferred timing and the firmware's list */
#include <string.h>
#include "gopmode.h"
#include "test.h"

static void edid(uint8_t *e, uint32_t w, uint32_t h, int interlaced)
{
    memset(e, 0, 128);
    for (int i = 1; i < 7; i++) e[i] = 0xff;
    e[54] = 0x02; e[55] = 0x3a;                         /* 148.5 MHz */
    e[56] = (uint8_t)w; e[58] = (uint8_t)(w >> 4 & 0xf0);
    e[59] = (uint8_t)h; e[61] = (uint8_t)(h >> 4 & 0xf0);
    e[71] = interlaced ? 0x80 : 0;
    uint8_t sum = 0;
    for (int i = 0; i < 127; i++) sum = (uint8_t)(sum + e[i]);
    e[127] = (uint8_t)-sum;
}

int main(void)
{
    static const struct gop_size m[] = { { 640, 480 }, { 1024, 768 }, { 1920, 1080 }, { 2560, 1440 }, { 1280, 1024 },
                                         { 0, 0 }, { 5120, 2880 } };
    const uint32_t n = sizeof(m) / sizeof(m[0]);
    struct gop_size none = { 0, 0 }, s;
    uint8_t e[128];

    SECTION("pixel formats");
    CHECK(gop_usable(0, 0, 0, 0, 1024, 1024, 768).width == 1024);               /* RGBX */
    CHECK(gop_usable(1, 0, 0, 0, 1088, 1024, 768).height == 768);               /* BGRX, padded lines */
    CHECK(gop_usable(2, 0xff0000, 0xff00, 0xff, 800, 800, 600).width == 800);
    CHECK(gop_usable(2, 0x3ff00000, 0xffc00, 0x3ff, 800, 800, 600).width == 0); /* 10 bits a channel */
    CHECK(gop_usable(2, 0xf800, 0x7e0, 0x1f, 800, 800, 600).width == 0);        /* 16 bits a pixel */
    CHECK(gop_usable(3, 0, 0, 0, 800, 800, 600).width == 0);                    /* no linear framebuffer */
    CHECK(gop_usable(1, 0, 0, 0, 799, 800, 600).width == 0);

    SECTION("EDID");
    edid(e, 1920, 1080, 0);
    CHECK(gop_edid_size(e, 128, &s) && s.width == 1920 && s.height == 1080);
    edid(e, 3840, 2160, 0);
    CHECK(gop_edid_size(e, 256, &s) && s.width == 3840 && s.height == 2160);
    CHECK(!gop_edid_size(e, 127, &s) && !s.width);
    CHECK(!gop_edid_size(NULL, 128, &s));
    e[100]++;                                           /* the checksum */
    CHECK(!gop_edid_size(e, 128, &s));
    edid(e, 1920, 540, 1);
    CHECK(!gop_edid_size(e, 128, &s));
    edid(e, 1920, 1080, 0);
    e[3] = 0;                                           /* the header */
    CHECK(!gop_edid_size(e, 128, &s));
    memset(e, 0, sizeof(e));
    CHECK(!gop_edid_size(e, 128, &s));

    SECTION("with the monitor's size");
    struct gop_size fhd = { 1920, 1080 }, uhd = { 3840, 2160 }, odd = { 1600, 1200 }, huge = { 7680, 4320 };
    CHECK(gop_choose(m, n, fhd, 1) == 2);               /* from 1024x768 */
    CHECK(gop_choose(m, n, fhd, 3) == 2);               /* down from a larger mode to the monitor's own */
    CHECK(gop_choose(m, n, fhd, 2) == -1);              /* already set */
    CHECK(gop_choose(m, n, uhd, 1) == 3);               /* not listed: the largest inside it */
    CHECK(gop_choose(m, n, huge, 1) == 3);              /* capped: 5120x2880 is never taken */
    CHECK(gop_choose(m, n, odd, 1) == 4);               /* 1280x1024 is the largest inside 1600x1200 */

    SECTION("without it");
    CHECK(gop_choose(m, n, none, 1) == 2);              /* nothing above 1920x1080 */
    CHECK(gop_choose(m, n, none, 3) == -1);             /* the firmware's larger mode stays */
    CHECK(gop_choose(m, n, none, 2) == -1);
    CHECK(gop_choose(m, n, none, 5) == 2);              /* the current one cannot be drawn in */
    CHECK(gop_choose(m, n, none, 99) == 2);

    SECTION("nothing to take");
    static const struct gop_size bad[] = { { 0, 0 }, { 0, 0 } };
    CHECK(gop_choose(bad, 2, fhd, 0) == -1);
    CHECK(gop_choose(m, 0, fhd, 0) == -1);
    static const struct gop_size twice[] = { { 1920, 1080 }, { 1920, 1080 } };
    CHECK(gop_choose(twice, 2, fhd, 1) == -1);          /* the current one wins among equals */
    return test_end("gopmode_test");
}
