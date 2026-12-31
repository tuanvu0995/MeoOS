/* HDA controller: stopping, reset and the two rings that carry verbs (CORB, commands) and responses (RIRB).
 * Everything is polled. See hda_hw.h. */
#include "hda_hw.h"

#define RUN_WAIT_US     10          /* step and number of steps of the waits for an engine to stop: 10 ms */
#define RUN_WAIT_N      1000
#define RESET_MS        100         /* longest wait for the controller to enter or leave reset */
#define CODEC_MS        100         /* longest wait for a first codec to report after the reset */
#define VERB_SPIN_N     100         /* 2 us each: an answer takes about two frames of 21 us */
#define VERB_MS         50          /* then sleeping, this long at most */

static bool wait8(unsigned reg, uint8_t mask, uint8_t want)
{
    for (unsigned i = 0; i < RUN_WAIT_N; i++) {
        if ((hda_r8(reg) & mask) == want) return true;
        platform_delay_us(RUN_WAIT_US);
    }
    return false;
}

static unsigned streams(void) { return ((hda.gcap >> 8) & 0xF) + ((hda.gcap >> 12) & 0xF) + ((hda.gcap >> 3) & 0x1F); }

bool hda_ctl_stop(void)
{
    bool ok = true;
    unsigned n = streams();
    hda_w32(HDA_INTCTL, 0);
    for (unsigned i = 0; i < n; i++) hda_w8(HDA_SD(i) + SD_CTL, 0);
    hda_w8(HDA_CORBCTL, 0);
    hda_w8(HDA_RIRBCTL, 0);
    hda_w32(HDA_DPLBASE, 0);
    for (unsigned i = 0; i < n; i++) ok &= wait8(HDA_SD(i) + SD_CTL, SDCTL_RUN, 0);
    ok &= wait8(HDA_CORBCTL, CORBCTL_RUN, 0);
    ok &= wait8(HDA_RIRBCTL, RIRBCTL_DMA, 0);
    return ok;
}

bool hda_ctl_halt(void)
{
    bool ok = hda_ctl_stop();
    hda_w32(HDA_GCTL, hda_r32(HDA_GCTL) & ~GCTL_CRST);     /* held in reset: it reads and writes nothing */
    for (unsigned i = 0; i < RUN_WAIT_N && (hda_r32(HDA_GCTL) & GCTL_CRST); i++) platform_delay_us(RUN_WAIT_US);
    return ok && !(hda_r32(HDA_GCTL) & GCTL_CRST);
}

static bool wait_crst(uint32_t want)
{
    for (unsigned ms = 0; ms < RESET_MS; ms++) {
        if ((hda_r32(HDA_GCTL) & GCTL_CRST) == want) return true;
        task_sleep(1);
    }
    return false;
}

bool hda_ctl_reset(void)
{
    if (hda_r32(HDA_GCTL) & GCTL_CRST) {
        if (!hda_ctl_stop()) kprintf("[hda] an engine did not stop before the reset\n");
        hda_w16(HDA_STATESTS, 0x7FFF);          /* what reports after the reset is what is there now */
    }
    hda_w32(HDA_GCTL, hda_r32(HDA_GCTL) & ~GCTL_CRST);
    if (!wait_crst(0)) return false;
    task_sleep(2);                              /* the link stays in reset at least 100 us */
    hda_w32(HDA_GCTL, hda_r32(HDA_GCTL) | GCTL_CRST);
    if (!wait_crst(GCTL_CRST)) return false;
    task_sleep(2);                              /* codecs report within 25 frames (521 us) */
    for (unsigned ms = 0; ms < CODEC_MS && !hda_r16(HDA_STATESTS); ms++) task_sleep(1);
    return true;
}

/* The largest size the ring supports: its size register holds what it can in bits 7:4 */
static unsigned ring_size(unsigned reg)
{
    static const struct { uint8_t cap, code; uint16_t n; } sizes[] = { { 0x40, 2, 256 }, { 0x20, 1, 16 }, { 0x10, 0, 2 } };
    uint8_t v = hda_r8(reg);
    for (unsigned i = 0; i < 3; i++) {
        if (!(v & sizes[i].cap)) continue;
        hda_w8(reg, sizes[i].code);
        return sizes[i].n;
    }
    static const uint16_t fixed[4] = { 2, 16, 256, 256 };
    return fixed[v & 3];                        /* one size only, already set */
}

/* The read pointer is reset by setting its top bit, seeing it set, clearing it and seeing it clear. An
 * emulation may not show the bit set: the wait is bounded and goes on. */
static void reset_corb_rp(void)
{
    hda_w16(HDA_CORBRP, CORBRP_RST);
    for (unsigned i = 0; i < 100 && !(hda_r16(HDA_CORBRP) & CORBRP_RST); i++) platform_delay_us(10);
    hda_w16(HDA_CORBRP, 0);
    for (unsigned i = 0; i < 100 && (hda_r16(HDA_CORBRP) & CORBRP_RST); i++) platform_delay_us(10);
}

bool hda_ctl_rings(void)
{
    unsigned dma = hda.gcap & 1 ? 0 : DMA_BELOW_4G;
    hda.corb = dma_alloc(256 * sizeof(uint32_t), 128, dma, &hda.corb_phys);
    hda.rirb = dma_alloc(256 * 2 * sizeof(uint32_t), 128, dma, &hda.rirb_phys);
    if (!hda.corb || !hda.rirb) return false;

    hda.corb_n = ring_size(HDA_CORBSIZE);
    hda_w32(HDA_CORBLBASE, (uint32_t)hda.corb_phys);
    hda_w32(HDA_CORBUBASE, (uint32_t)(hda.corb_phys >> 32));
    hda_w16(HDA_CORBWP, 0);
    reset_corb_rp();
    hda.rirb_n = ring_size(HDA_RIRBSIZE);
    hda_w32(HDA_RIRBLBASE, (uint32_t)hda.rirb_phys);
    hda_w32(HDA_RIRBUBASE, (uint32_t)(hda.rirb_phys >> 32));
    hda_w16(HDA_RIRBWP, RIRBWP_RST);
    /* a status after every response, cleared here after each; INTCTL keeps it from being an interrupt */
    hda_w16(HDA_RINTCNT, 1);
    hda_w8(HDA_RIRBSTS, RIRBSTS_ALL);
    hda.corb_wp = hda.rirb_rp = 0;

    __sync_synchronize();
    pci_set_master(hda.pci, true);
    hda_w8(HDA_CORBCTL, CORBCTL_RUN);
    hda_w8(HDA_RIRBCTL, RIRBCTL_DMA | RIRBCTL_RINTCTL);
    return true;
}

/* The response of codec 'cad' among what has arrived; unsolicited ones are dropped */
static bool take_response(unsigned cad, uint32_t *response)
{
    unsigned wp = hda_r16(HDA_RIRBWP) % hda.rirb_n;
    while (hda.rirb_rp != wp) {
        hda.rirb_rp = (hda.rirb_rp + 1) % hda.rirb_n;
        __sync_synchronize();
        uint32_t value = hda.rirb[2 * hda.rirb_rp], from = hda.rirb[2 * hda.rirb_rp + 1];
        if ((from & 0x10) || (from & 0xF) != cad) continue;
        *response = value;
        return true;
    }
    return false;
}

int hda_verb(void *ctx, unsigned nid, unsigned verb, unsigned payload, uint32_t *response)
{
    unsigned cad = *(const unsigned *)ctx;
    if (hda.dead & (1u << cad)) return -1;
    uint32_t cmd = (uint32_t)cad << 28 | (uint32_t)nid << 20 | (verb > 0xF ? verb << 8 | (payload & 0xFF)
                                                                          : verb << 16 | (payload & 0xFFFF));
    hda.rirb_rp = hda_r16(HDA_RIRBWP) % hda.rirb_n;             /* nothing older counts */
    hda.corb_wp = (hda.corb_wp + 1) % hda.corb_n;
    hda.corb[hda.corb_wp] = cmd;
    __sync_synchronize();
    hda_w16(HDA_CORBWP, (uint16_t)hda.corb_wp);
    bool got = false;
    for (unsigned i = 0; i < VERB_SPIN_N && !(got = take_response(cad, response)); i++) platform_delay_us(2);
    for (unsigned ms = 0; ms < VERB_MS && !got; ms++) {
        task_sleep(1);
        got = take_response(cad, response);
    }
    hda_w8(HDA_RIRBSTS, RIRBSTS_ALL);
    if (got) return 0;
    hda.dead |= (uint16_t)(1u << cad);
    kprintf("[hda] codec %u did not answer verb %08x\n", cad, (unsigned)cmd);
    return -1;
}
