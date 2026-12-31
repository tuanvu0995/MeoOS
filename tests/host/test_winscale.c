/* Host tests of include/winscale.h: the choice of the size, and the mapping between logical and
 * real.
 * Run with tools/ui-scale-test.sh. */
#include <stdio.h>
#include "winscale.h"
#include "gfx.h"
#include "win_scale.h"

static int failed, checks;
#define CHECK(cond, what) do { checks++; if (!(cond)) { if (failed++ < 20) printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, what); } } while (0)

static void choice(void)
{
    CHECK(winscale_setting(100) == 100 && winscale_setting(125) == 125 && winscale_setting(110) == 100 && winscale_setting(0) == 100, "the setting");
    CHECK(winscale_effective(125, 1280, 800, 100) == 125, "125 fits 1280x800");
    CHECK(winscale_effective(150, 1280, 800, 100) == 100, "150 does not: the size stays");
    CHECK(winscale_effective(150, 1280, 800, 125) == 125, "also a size that is not 100");
    CHECK(winscale_effective(125, 800, 600, 90) == 90 && winscale_effective(90, 800, 600, 100) == 90, "800x600");
    CHECK(winscale_effective(100, 640, 480, 100) == 100 && winscale_effective(77, 1920, 1080, 125) == 100, "100 always applies");
    CHECK(winscale_of_window(0, 150) == 100 && winscale_of_window(C3_WIN_F_REAL_PIXELS, 150) == 150, "only a flagged window follows");
}

static void mapping(void)
{
    static const int P[] = { 90, 100, 125, 150 };
    for (int k = 0; k < 4; k++) {
        int p = P[k];
        for (int r = -200; r < 2000; r++) {
            int l = winscale_pointer(r, p);
            CHECK(gfx_px(l, p) <= r && r < gfx_px(l + 1, p), "the logical pixel holds the real one");
        }
        for (int lw = 1; lw < 60; lw++) {
            int w, h;
            winscale_client(lw, lw, p, &w, &h);
            for (int x = 0; x < lw; x++) {
                struct winscale_rect d;
                if (!winscale_damage(x, x, 1, 1, p, w, h, &d)) { CHECK(gfx_px(x, p) >= w, "only nothing outside the buffer"); continue; }
                CHECK(d.x0 <= gfx_px(x, p) && d.x1 >= (gfx_px(x + 1, p) < w ? gfx_px(x + 1, p) : w) && d.x1 <= w && d.y1 <= h, "damage covers what is drawn");
            }
        }
    }
    struct winscale_rect d;
    CHECK(!winscale_damage(5, 5, 0, 3, 125, 100, 100, &d) && !winscale_damage(500, 0, 5, 5, 125, 100, 100, &d), "nothing left");
}

int main(void)
{
    choice();
    mapping();
    printf("%d checks, %d failed\n", checks, failed);
    return failed != 0;
}
