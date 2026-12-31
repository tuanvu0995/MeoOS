/* The rules of full screen windows (gui/fullscreen.c): who may enter, and the one press that entering takes.
 * The drawing calls of the line are stand-ins that note where they are asked to draw. */
#include <string.h>
#include "fullscreen.h"
#include "c3os_syscall.h"
#include "test.h"

static int fills, outside, paws;
static int bx, by, bw, bh;

static bool inside(int x, int y, int w, int h) { return x >= bx && y >= by && x + w <= bx + bw && y + h <= by + bh; }
void gfx_fill(struct gfx_surface *s, int x, int y, int w, int h, uint32_t c) { fills++; outside += !inside(x, y, w, h); }
int gfx_text_width(int font, const char *t) { return 8 * (int)strlen(t); }
int gfx_font_height(int font) { return 16; }
int gfx_text(struct gfx_surface *s, int font, int x, int y, const char *t, uint32_t c)
{
    outside += !inside(x, y, gfx_text_width(font, t), 16);
    return gfx_text_width(font, t);
}
void icon_draw(struct gfx_surface *s, int size, const char *name, int x, int y, uint32_t c)
{
    paws += !strcmp(name, "leader") && size == 12 && inside(x, y, size, size);
}

int main(void)
{
    const struct fs_asker good = { .focused = true };
    struct fs_press press = { 0 };

    SECTION("a press opens the way once, for a second");
    CHECK(fs_may_enter(&good, &press, 5000) == -C3_EPERM);      /* none yet */
    fs_pressed(&press, 5000);
    CHECK(fs_may_enter(&good, &press, 5000) == 0);
    CHECK(fs_may_enter(&good, &press, 6000) == 0);
    CHECK(fs_may_enter(&good, &press, 6001) == -C3_EPERM);
    fs_used(&press);
    CHECK(fs_may_enter(&good, &press, 5001) == -C3_EPERM);
    fs_pressed(&press, 0xFFFFFF00u);                           /* the millisecond counter wraps */
    CHECK(fs_may_enter(&good, &press, 0x100u) == 0);

    SECTION("who is refused");
    fs_pressed(&press, 100);
    struct fs_asker a = good;
    a.focused = false; CHECK(fs_may_enter(&a, &press, 100) == -C3_EPERM);
    a = good; a.dialog = true; CHECK(fs_may_enter(&a, &press, 100) == -C3_EPERM);
    a = good; a.frameless = true; CHECK(fs_may_enter(&a, &press, 100) == -C3_EPERM);
    a = good; a.trusted = true; CHECK(fs_may_enter(&a, &press, 100) == -C3_EPERM);
    a = good; a.locked = true; a.prompt = true; CHECK(fs_may_enter(&a, &press, 100) == -C3_EPERM);
    a = good; a.prompt = true; a.focused = false; CHECK(fs_may_enter(&a, &press, 100) == -C3_EAGAIN);
    CHECK(fs_may_enter(&good, &press, 100) == 0);              /* a refusal used nothing up */

    SECTION("the line again after a minute, not to built-in apps");
    CHECK(!fs_hint_again(true, FS_IDLE_MS - 1) && fs_hint_again(true, FS_IDLE_MS));
    CHECK(!fs_hint_again(false, 10 * FS_IDLE_MS));

    SECTION("the line");
    fs_hint_rect(1280, &bx, &by, &bw, &bh);
    CHECK(by == 24 && bh == 28 && bx == (1280 - bw) / 2);
    CHECK(bw == 8 * 27 + 12 + 2 * 13);
    struct gfx_surface s = { 0 };
    fs_hint_draw(&s, 1280);
    CHECK(fills == 2 && paws == 1 && outside == 0);
    return test_end("fullscreen_test");
}
