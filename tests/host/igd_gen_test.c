/* Which generation table a driver build picks (drivers/intel/igd_gen.h). Linked with igd_gen12.c, as the intel_gpu
 * module is: every Rocket Lake id, and 4C8B (the owner's PC) above all, gets the Gen12 table with the Gen12 values
 * the display core used before there were tables; no Broadwell id gets anything. The Gen8 side is in igd8_test.c. */
#include <string.h>
#include "igd.h"
#include "igd_gen.h"
#include "igd_regs.h"
#include "test.h"

uint32_t igd_mock_rd32(uint32_t reg) { (void)reg; return 0; }
void     igd_mock_wr32(uint32_t reg, uint32_t v) { (void)reg; (void)v; }
uint64_t igd_mock_rd64(uint32_t reg) { (void)reg; return 0; }
void     igd_mock_wr64(uint32_t reg, uint64_t v) { (void)reg; (void)v; }

int main(void)
{
    SECTION("4C8B takes the Gen12 paths");
    const struct igd_gen *g = igd_gen_for(IGD_PCI_VENDOR, 0x4C8B);
    CHECK(g && !strcmp(g->name, "Gen12"));
    CHECK(g->planes == IGD_NUM_PLANES && g->stride_unit == 64 && g->stride_mask == IGD_PLANE_STRIDE_MASK);
    CHECK(!g->flips_at_start);
    CHECK(g->tile_mask == IGD_PLANE_TILE_MASK && g->pipe_flip_done == IGD_PIPE_IRQ_FLIP_DONE);
    CHECK(g->irq_outer == IGD_GFX_MSTR_IRQ && g->irq_outer_display == IGD_MSTR_DISPLAY);
    CHECK(g->well_reg[0] == IGD_PWR_WELL_CTL1 && g->well_reg[1] == IGD_PWR_WELL_CTL2);
    CHECK(g->layout->engines == 4 && g->layout->fw_fallback && g->layout->fw_req[1]);
    CHECK(g->cursor_setup && g->cursor_release && g->render_stop && g->render_lock && g->render_unlock);

    SECTION("every listed Rocket Lake id takes the same table, nothing else does");
    int ok = 1;
#define ID(device) ok &= igd_gen_for(IGD_PCI_VENDOR, device) == g;
    IGD_DEVICE_IDS(ID)
#undef ID
    CHECK(ok);
    CHECK(!igd_gen_for(IGD_PCI_VENDOR, 0x162B) && !igd_gen_for(IGD_PCI_VENDOR, 0x1616));
    CHECK(!igd_gen_for(IGD_PCI_VENDOR, 0x9A49) && !igd_gen_for(0x10DE, 0x4C8B));
    return test_end("igd_gen_test");
}
