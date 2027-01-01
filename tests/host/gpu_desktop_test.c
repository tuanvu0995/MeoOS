/* The rules of the GPU desktop at boot (include/gpu_desktop.h) */
#include "test.h"
#include "gpu_desktop.h"

int main(void)
{
    CHECK(gd_refusal(true, true, NULL, false) == NULL);
    CHECK(gd_refusal(false, true, NULL, false) != NULL);
    CHECK(gd_refusal(true, false, NULL, false) != NULL);
    CHECK(gd_refusal(true, true, "no package", false) != NULL);
    CHECK(gd_refusal(true, true, NULL, true) != NULL);

    const struct gd_package good = { .installed = true, .vendor = true, .roots_file = true, .vcode = COMPOSER_MIN_VCODE };
    CHECK(gd_package_refusal(&good) == NULL);
    struct gd_package p = good;
    p.installed = false;
    CHECK(gd_package_refusal(&p) != NULL);
    p = good;
    p.vendor = false;                       /* another key's package under the same name */
    CHECK(gd_package_refusal(&p) != NULL);
    p = good;
    p.roots_file = false;
    CHECK(gd_package_refusal(&p) != NULL);
    p = good;
    p.vcode = 1u << 20;                     /* 1.0.0 */
    CHECK(gd_package_refusal(&p) != NULL);
    p.vcode = COMPOSER_END_VCODE;
    CHECK(gd_package_refusal(&p) != NULL);
    p.vcode = COMPOSER_END_VCODE - 1;
    CHECK(gd_package_refusal(&p) == NULL);

    const char *const words[] = { "none", "off", "package", "starting", "on", "blocked", "lost" };
    for (int i = GD_PHASE_NONE; i <= GD_PHASE_LOST; i++) CHECK(!strcmp(gd_phase_word((enum gd_phase)i), words[i]));
    /* what an install or an update cures, and what it does not */
    p = good;
    p.installed = false;
    CHECK(gd_package_phase(&p) == GD_PHASE_PACKAGE);
    p = good;
    p.vcode = 1u << 20;                     /* 1.0.0 */
    CHECK(gd_package_phase(&p) == GD_PHASE_PACKAGE);
    p.vendor = false;                       /* another key's, old or not */
    CHECK(gd_package_phase(&p) == GD_PHASE_BLOCKED);
    p = good;
    p.vcode = COMPOSER_END_VCODE;
    CHECK(gd_package_phase(&p) == GD_PHASE_BLOCKED);
    p = good;
    p.vendor = false;
    CHECK(gd_package_phase(&p) == GD_PHASE_BLOCKED);
    p = good;
    p.roots_file = false;                   /* a composer that others may change */
    CHECK(gd_package_phase(&p) == GD_PHASE_BLOCKED);

    const uint32_t v = COMPOSER_MIN_VCODE + 1;                  /* 1.1.1 */
    CHECK(gd_mark_counts("", v));
    CHECK(gd_mark_counts("the GPU desktop was being started\n", v));       /* 0.1.5 and earlier */
    CHECK(gd_mark_counts("the GPU desktop was being started\nmeo-vulkan 1049601\n", v));
    CHECK(!gd_mark_counts("the GPU desktop was being started\nmeo-vulkan 1049600\n", v));
    CHECK(gd_mark_counts("the GPU desktop was being started\nmeo-vulkan 10496x0\n", v));
    CHECK(gd_mark_counts("the GPU desktop was being started\nmeo-vulkan 1049600", v));   /* cut off */
    CHECK(gd_mark_counts("the GPU desktop was being started\nmeo-vulkan 99999999999999999999\n", v));
    CHECK(gd_mark_counts("the GPU desktop was being started\nmeo-vulkan \n", v));

    struct gd_state s = { 0 };
    gd_started(&s, 1000);
    CHECK(gd_step(&s, 2000, true, true, false) == GD_WAIT);
    CHECK(gd_step(&s, 1000 + GD_GOOD_MS, true, true, false) == GD_CLEAR_MARK);
    CHECK(gd_step(&s, 3000 + GD_GOOD_MS, true, true, false) == GD_WAIT);
    /* not drawing for a while is allowed, for longer it is one retry, then the end */
    uint32_t t = 3000 + GD_GOOD_MS;
    CHECK(gd_step(&s, t + GD_AWAY_MS - 1, true, false, false) == GD_WAIT);
    CHECK(gd_step(&s, t + GD_AWAY_MS, true, false, false) == GD_RETRY);
    gd_started(&s, t + 50000);
    CHECK(gd_step(&s, t + 50001, false, false, false) == GD_STOP);

    struct gd_state d = { 0 };          /* a composer that ends is restarted at once, but only once */
    gd_started(&d, 0);
    CHECK(gd_step(&d, 1, false, false, false) == GD_RETRY);
    CHECK(gd_step(&d, 2, false, false, false) == GD_STOP);

    struct gd_state l = { 0 };          /* a lost GPU is never retried */
    gd_started(&l, 0);
    CHECK(gd_step(&l, 1, true, true, true) == GD_WAIT);      /* a submission under way */
    CHECK(gd_step(&l, 2, true, false, true) == GD_WAIT);     /* one late frame */
    CHECK(gd_step(&l, 1 + GD_AWAY_MS, true, false, true) == GD_STOP_LOST);
    CHECK(gd_step(&l, 2 + GD_AWAY_MS, false, false, true) == GD_STOP_LOST);
    return test_end("gpu_desktop_test");
}
