/* TEST PROGRAM (make TESTS=1, tools/proc-test.py): the atlases of the other interface sizes (proc/atlas.c,
 * docs/graphics/ui-scale.md), which are unpacked by the first program that reads them.
 *
 *   atlastest           starts four programs that draw at 125 and 150 % at once, then compares what they drew
 *                       with its own drawing, and checks that the range cannot be written
 *
 * The other forms are the programs it starts: "draw <sum>" draws and compares, "write" must be ended. */
#include "c3os.h"
#include "c3sys.h"
#include "c3os_syscall.h"
#include "gfx.h"
#include "icons.h"

#define ATLAS (C3_SYSPAGE - 0x06000000ull)      /* USER_ATLAS_BASE (include/proc.h) */
#define W 300
#define H 100

static uint32_t px[W * H];
static int failed;

static void check(const char *what, bool ok)
{
    printf("  %s  %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) failed = 1;
}

/* FNV-1a of a sample drawn at percent */
static uint32_t drawing(int percent)
{
    struct gfx_surface s;
    gfx_surface_init(&s, px, W, H, W);
    gfx_set_scale(&s, percent);
    gfx_fill(&s, 0, 0, 200, 60, 0xFF202020);
    for (int f = 0; f < GFX_FONT_COUNT; f++) gfx_text(&s, f, 2, f * 10, "WMm@% Ag 0123", 0xFFFFFFFF);
    icon12(&s, "gear", 150, 4, 0xFFFFFFFF);
    uint32_t sum = 2166136261u;
    for (int i = 0; i < W * H; i++) sum = (sum ^ px[i]) * 16777619u;
    return sum;
}

static int start(const char *what, const char *arg)
{
    const char *argv[] = { "atlastest", what, arg, NULL };
    struct c3_spawn req = { .program = "atlastest", .argv = argv };
    return c3_spawn(&req);
}

static int ended(int pid)
{
    int status = -1;
    return waitpid(pid, &status, 0) == pid ? status : -1;
}

int main(int argc, char **argv)
{
    if (argc > 2 && !strcmp(argv[1], "draw")) {
        char sum[16];
        snprintf(sum, sizeof(sum), "%u", drawing(125) ^ drawing(150));
        if (!strcmp(argv[2], "any")) return 0;
        return strcmp(sum, argv[2]) != 0;
    }
    if (argc > 1 && !strcmp(argv[1], "write")) {
        *(volatile uint8_t *)ATLAS = 1;
        return 0;                               /* not reached */
    }
    int pid[4];
    bool ok = true;
    for (int i = 0; i < 4; i++) pid[i] = start("draw", "any");
    for (int i = 0; i < 4; i++) ok &= pid[i] > 0 && !ended(pid[i]);
    check("four programs draw at 125 and 150 % at once", ok);
    uint32_t big = drawing(125) ^ drawing(150);
    check("every size is there", !c3_sys()->atlas_failed);
    check("and is drawn from its own atlas", gfx_fonts_scaled[1][GFX_BODY].count > 0 && gfx_glyph_find(GFX_BODY, 'H', NULL)
          && gfx_fonts_scaled[1][GFX_BODY].glyphs['H' - ' '].h > gfx_fonts[GFX_BODY].glyphs['H' - ' '].h);
    char sum[16];
    snprintf(sum, sizeof(sum), "%u", big);
    int p = start("draw", sum);
    check("another program draws the same pixels", p > 0 && !ended(p));
    p = start("write", "");
    check("a write into an atlas ends the program", p > 0 && ended(p) != 0);
    check("and mprotect() cannot make it writable", SC3(SYS_mprotect, ATLAS, 4096, 3) == -C3_EACCES);
    printf(failed ? "atlastest: FAILED\n" : "atlastest: all passed\n");
    return failed;
}
