/* TEST PROGRAM (user/tests): built into the image only with `make TESTS=1`. Not an app; apps are Rust.
 *
 * captest: the capture calls (include/win.h, "Capture") seen from a process. Driven by
 * tools/capture-qemu-test.py, which also installs it as a package of the vendor and of a third party.
 *   captest try        capture the screen and list the targets; prints "R screen <result>", "R targets <n>"
 *   captest privacy    what a capture must never show: a private window, a trusted window (system only),
 *                      and a covered window that must still come out whole. Needs a display.
 *   captest hold       open a red window that is marked private and keep it until it is closed */
#include "c3os.h"
#include "c3sys.h"
#include "sandbox.h"
#include "win.h"

/* The manifest: what an installed copy may ask for */
__attribute__((used, section(".note.c3os"), aligned(4))) static const struct {
    uint32_t namesz, descsz, type;
    char name[8];
    struct sbx_manifest m;
} note = { 5, sizeof(struct sbx_manifest), SBX_NOTE_TYPE, "c3os",
           { SBX_MANIFEST_VERSION, sizeof(struct sbx_manifest), SBX_BIT(SBX_SCREEN), 0, 0 } };

#define RED   0xFF0000u
#define GREEN 0x00FF00u

static int bad;
#define CHECK(what, ok) do { if (ok) printf("  ok   %s\n", what); else { printf("  FAIL %s\n", what); bad++; } } while (0)

static uint32_t *screen;
static int sw, sh;

static int shoot(uint32_t source, int win, uint32_t *dst, int w, int h, struct win_capture_info *info)
{
    struct win_capture_req req = { .size = sizeof(req), .source = source, .win = win };
    return win_capture(&req, dst, w * 4, w, h, info);
}

static int count(const uint32_t *px, int n, uint32_t color)
{
    int c = 0;
    for (int i = 0; i < n; i++) c += (px[i] & 0xFFFFFF) == color;
    return c;
}

static int open_window(const char *title, int x, int y, uint32_t color)
{
    struct win_opts o = { .size = sizeof(o), .title = title, .x = x, .y = y, .w = 200, .h = 120 };
    int id = win_create_ex(&o);
    struct gfx_surface s;
    if (id >= 0 && !win_surface(id, &s)) {
        for (int i = 0; i < s.h; i++)
            for (int k = 0; k < s.w; k++) s.px[i * s.stride + k] = color;
        win_present(id);
    }
    sleep_ms(300);
    return id;
}

/* How many pixels of `color` the screen capture holds, or -1 when it was refused */
static int on_screen(uint32_t color)
{
    int r = shoot(WIN_CAP_SCREEN, 0, screen, sw, sh, NULL);
    return r ? -1 : count(screen, sw * sh, color);
}

static bool listed(int id)
{
    struct win_capture_target t[32];
    int n = win_capture_targets(t, 32);
    for (int i = 0; i < n; i++)
        if (t[i].id == id) return true;
    return false;
}

/* Capture one window: the number of pixels of `color` in it, or the negative result */
static int in_window(int id, uint32_t color)
{
    struct win_capture_info info = { 0, 0 };
    int r = shoot(WIN_CAP_WINDOW, id, NULL, 0, 0, &info);
    if (r != WIN_CAP_SIZE) return r;
    uint32_t *px = malloc((size_t)info.w * info.h * 4);
    if (!px) return WIN_CAP_BUSY;
    r = shoot(WIN_CAP_WINDOW, id, px, info.w, info.h, NULL);
    int n = r ? r : count(px, info.w * info.h, color);
    free(px);
    return n;
}

static void privacy(void)
{
    /* the frame border lies over the outermost client pixels, and the lower corners are round */
    const int most = 200 * 120 - (200 + 2 * 120) - 64;
    int red = open_window("Red", 100, 100, RED);
    CHECK("a window is in the screen capture", on_screen(RED) >= most);
    CHECK("... is listed as a target", listed(red));
    CHECK("... and is captured alone", in_window(red, RED) >= most);

    int green = open_window("Green", 140, 130, GREEN);
    CHECK("another window covers part of it on screen", on_screen(RED) < most);
    CHECK("the covered window is still captured whole", in_window(red, RED) >= most);
    CHECK("... with nothing of the window in front", in_window(red, GREEN) == 0);
    win_close(green);
    sleep_ms(300);

    int moved = open_window("Edge", sw - 40, sh - 40, GREEN);
    CHECK("a window at the edge of the screen is captured whole", in_window(moved, GREEN) >= most);
    win_close(moved);
    sleep_ms(300);

    CHECK("mark private", win_set_no_capture(red, true) == 0);
    CHECK("a private window is not in the screen capture", on_screen(RED) == 0);
    CHECK("... is not listed", !listed(red));
    CHECK("... and cannot be captured by its id", in_window(red, RED) == WIN_CAP_NOWIN);
    CHECK("take the mark off", win_set_no_capture(red, false) == 0);
    CHECK("... it holds until the window presents again", on_screen(RED) == 0);
    win_present(red);                   /* the mark holds until a frame without the secret was presented */
    sleep_ms(300);
    CHECK("... and then it is captured again", on_screen(RED) >= most);
    win_close(red);
    sleep_ms(300);

    int prompt = open_window("Prompt", 100, 100, RED);
    CHECK("mark a window trusted (a permission or password prompt)", win_set_trusted(prompt) == 0);
    sleep_ms(300);
    CHECK("a trusted window is not in the screen capture", on_screen(RED) == 0);
    CHECK("... is not listed", !listed(prompt));
    CHECK("... and cannot be captured by its id", in_window(prompt, RED) == WIN_CAP_NOWIN);
    win_close(prompt);
}

/* Pixels of the 24 x 24 cell centred at (cx, cy) that are not the color of its corner: the bell, when the
 * cell is the bell's */
static int drawn_at(int cx, int cy)
{
    struct win_capture_req req = { .size = sizeof(req), .source = WIN_CAP_RECT, .x = cx - 12, .y = cy - 12, .w = 24, .h = 24 };
    static uint32_t px[24 * 24];
    if (win_capture(&req, px, 24 * 4, 24, 24, NULL)) return -1;
    return 24 * 24 - count(px, 24 * 24, px[0] & 0xFFFFFF);
}

int main(int argc, char **argv)
{
    if (argc < 2) { printf("usage: captest try | privacy | hold\n"); return 2; }
    if (!strcmp(argv[1], "hold")) {
        int id = open_window("Secret", 300, 200, RED);
        win_set_no_capture(id, true);
        struct win_event ev;
        while (win_wait(id, &ev, WIN_WAIT_FOREVER) > 0 && ev.type != WIN_EV_CLOSE) { }
        return 0;
    }
    if (!strcmp(argv[1], "bell") && argc > 3) {
        printf("R bell %d\n", drawn_at(atoi(argv[2]), atoi(argv[3])));
        return 0;
    }
    win_screen_size(&sw, &sh);
    if (sw <= 0 || sh <= 0) { sw = 800; sh = 600; }
    screen = malloc((size_t)sw * sh * 4);
    if (!screen) return 1;
    if (!strcmp(argv[1], "try")) {
        struct win_capture_target t[8];
        printf("R screen %d\n", shoot(WIN_CAP_SCREEN, 0, screen, sw, sh, NULL));
        int n = win_capture_targets(t, 8);
        printf("R targets %d\n", n < 0 ? n : 0);
        return 0;
    }
    if (strcmp(argv[1], "privacy")) { printf("captest: unknown command\n"); return 2; }
    privacy();
    printf("captest: %d failed\n", bad);
    return bad != 0;
}
