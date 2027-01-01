/* Host test of the Intel register dump on a Broadwell (Gen8) machine: the mock machine of dump_test.c (BAR0
 * read-only, every write a failure), with a MacBook's firmware screen: the eDP transcoder fed by pipe A at
 * 2560x1600, a linear plane with its stride in bytes. */
#define main dump12_main
#include "dump_test.c"
#undef main
#include "igd_gen8_regs.h"

#define W8      2560
#define H8      1600
#define PITCH8  (W8 * 4)
#define PAGES8  ((PITCH8 * H8 + 4095) / 4096)

static void macbook(void)
{
    gpu.device = 0x162B;
    bfb.width = W8; bfb.height = H8; bfb.pitch = PITCH8;
    memset(mmio, 0, 0x800000);                          /* registers only: the Gen12 screen of machine() goes */
    set(IGD8_TRANS_EDP + IGD8_DDI_FUNC_CTL, IGD8_DDI_FUNC_ENABLE | IGD8_EDP_INPUT_A_ONOFF << IGD8_DDI_EDP_INPUT_SHIFT);
    set(IGD8_TRANS_EDP + IGD8_CONF, IGD8_CONF_ENABLE);
    set(IGD_PIPE_SRC(0), (W8 - 1) << 16 | (H8 - 1));
    set(IGD8_DSPCNTR(0), IGD8_PLANE_ENABLE | IGD8_PLANE_FMT_BGRX888);
    set(IGD8_DSPSTRIDE(0), PITCH8);
    set(IGD8_DSPSURF(0), SURF);
    set(IGD8_WM0_PIPE(0), 0x00281000);
    for (uint32_t i = 0; i < PAGES8; i++) {
        uint64_t e = (STOLEN + SURF + i * 4096ull) | IGD_PTE_PRESENT;
        memcpy(mmio + IGD_GGTT_OFFSET + (SURF / 4096 + i) * 8, &e, 8);
    }
}

static void gen8_screen(void)
{
    macbook();
    run();
    CHECK(SAID("Gen8 (Broadwell): listed by the module intel_gen8"));
    CHECK(SAID("the eDP transcoder takes its picture from pipe A"));
    CHECK(SAID("pipe A: powered") && SAID("pipe B: its power well is off") && SAID("pipe C: its power well is off"));
    CHECK(SAID("DSPSTRIDE [0x70188] = 0x00002800") && SAID("WM0_PIPE_A [0x45100] = 0x00281000"));
    CHECK(!SAID("PLANE_CTL") && !SAID("DBUF"));         /* nothing of Gen12 is read */
    CHECK(SAID("WM0_PIPE_C [0x45200]"));
    CHECK(SAID("2560x1600, stride 10240"));
    CHECK(SAID("4000 of 4000 entries present; physically contiguous for the first 4000"));
    CHECK(SAID("nothing was written") && mapped == IGD_MMIO_SIZE);
}

/* A sibling (HD 5500): read as Gen8, listed by no driver */
static void gen8_sibling(void)
{
    macbook();
    gpu.device = 0x1616;
    run();
    CHECK(SAID("read as Gen8; no driver lists it") && SAID("the eDP transcoder takes its picture from pipe A"));
    CHECK(SAID("done:"));
}

/* The display well on, pipe B lit for the eDP panel */
static void gen8_pipe_b(void)
{
    macbook();
    set(IGD8_PWR_WELL_DRIVER, IGD8_PWR_WELL_REQUEST | IGD8_PWR_WELL_STATE);
    set(IGD8_TRANS_EDP + IGD8_DDI_FUNC_CTL, IGD8_DDI_FUNC_ENABLE | IGD8_EDP_INPUT_B_ONOFF << IGD8_DDI_EDP_INPUT_SHIFT);
    set(IGD8_DSPCNTR(0), 0);
    set(IGD_PIPE_SRC(1), (W8 - 1) << 16 | (H8 - 1));
    set(IGD8_DSPCNTR(1), IGD8_PLANE_ENABLE | IGD8_PLANE_FMT_BGRX888);
    set(IGD8_DSPSTRIDE(1), PITCH8);
    set(IGD8_DSPSURF(1), SURF);
    run();
    CHECK(SAID("takes its picture from pipe B") && SAID("pipe B: powered") && SAID("the primary plane is off"));
    CHECK(SAID("WM0_PIPE_C [0x45200]") && !SAID("skipped transcoder A"));
    CHECK(SAID("4000 of 4000 entries present") && SAID("done:"));
}

/* eDP off, the display well off: transcoder A, which pipe A would use, is in that well and is not read */
static void gen8_trans_a_off(void)
{
    macbook();
    set(IGD8_TRANS_EDP + IGD8_DDI_FUNC_CTL, 0);
    run();
    CHECK(SAID("the eDP transcoder is off") && SAID("pipe A: powered"));
    CHECK(SAID("skipped transcoder A: its power well is off") && SAID("done:"));
}

int main(void)
{
    mmio = mmap(NULL, IGD_MMIO_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (mmio == MAP_FAILED) { perror("mmap"); return 1; }
    scenario("Broadwell: the MacBook's eDP screen", gen8_screen);
    scenario("Broadwell: a sibling id", gen8_sibling);
    scenario("Broadwell: eDP on pipe B", gen8_pipe_b);
    scenario("Broadwell: eDP off, display well off", gen8_trans_a_off);
    return test_end("dump8_test");
}
