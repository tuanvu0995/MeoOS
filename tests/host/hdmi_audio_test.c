/* Host test of the graphics side of HDMI sound (drivers/intel/hdmi_audio.c and eld.c) against a mock of the registers
 * it reads and of a monitor on the DDC bus. The mock starts as the real PC was found (1920x1080, HDMI on DDI B);
 * the clock and audio values are made up, the PC's have not been read yet. It records every write. It proves the
 * logic and the order of writes, not that the hardware agrees. */
#include <stdarg.h>
#include <string.h>
#include "hdmi_audio.h"
#include "hdmi_audio_regs.h"
#include "eld.h"
#include "c3os_syscall.h"
#include "hda_hdmi.h"
#include "test.h"

void kprintf(const char *fmt, ...) { (void)fmt; }

/* ---- the mock ---- */

#define NREG 64
static struct { uint32_t reg, v; } regs[NREG];
static int nregs;
static uint32_t *slot(uint32_t r)
{
    for (int i = 0; i < nregs; i++) if (regs[i].reg == r) return &regs[i].v;
    regs[nregs].reg = r;
    regs[nregs].v = 0;
    return &regs[nregs++].v;
}

static struct { uint32_t reg, v; } wlog[256];
static int nlog, slept;
static uint32_t clock_ms;
static bool dragging;
static uint8_t edid[256];
static bool vblank_runs, nak;
static unsigned gm_at, gm_left;                 /* the read under way */

static uint32_t mock_rd(uint32_t r)
{
    if (r == IA_GMBUS3) {
        uint32_t v = 0;
        for (int k = 0; k < 4 && gm_left; k++, gm_left--) v |= (uint32_t)edid[gm_at++] << (8 * k);
        return v;
    }
    return *slot(r);
}

static void mock_wr(uint32_t r, uint32_t v)
{
    if (nlog < 256) { wlog[nlog].reg = r; wlog[nlog].v = v; nlog++; }
    *slot(r) = v;
    if (r != IA_GMBUS1) return;
    if (v & IA_GMBUS_SW_CLR_INT) *slot(IA_GMBUS2) = 0;
    else if (v & IA_GMBUS_CYCLE_STOP) *slot(IA_GMBUS2) = 0;
    else if (v & IA_GMBUS_CYCLE_INDEX) {
        CHECK((v & 0xff) == 0xa1);
        CHECK((v >> 16 & 0x1ff) == 128);
        CHECK(*slot(IA_GMBUS0) == IA_GMBUS_PIN_DDI_B);
        gm_at = v >> 8 & 0xff;
        gm_left = 128;
        *slot(IA_GMBUS2) = dragging ? IA_GMBUS_ACTIVE : nak ? IA_GMBUS_NAK : IA_GMBUS_HW_RDY | IA_GMBUS_WAIT_PHASE | IA_GMBUS_ACTIVE;
    }
}

static void mock_delay(uint32_t us) { static uint32_t owed; owed += us; clock_ms += owed / 1000; owed %= 1000; if (vblank_runs && us >= 1000) (*slot(IA_PIPE_FRMCNT(0)))++; }
static uint32_t mock_time(void) { return clock_ms; }
static void mock_sleep(uint32_t ms)
{
    slept += (int)ms;
    clock_ms += ms;
    if (vblank_runs) (*slot(IA_PIPE_FRMCNT(0)))++;
}

static void checksum(uint8_t *block)
{
    uint8_t sum = 0;
    for (int i = 0; i < 127; i++) sum = (uint8_t)(sum + block[i]);
    block[127] = (uint8_t)-sum;
}

/* A monitor with two-channel PCM and speakers */
static void make_edid(void)
{
    static const uint8_t head[12] = { 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x1e, 0x6d, 0x34, 0x12 };
    static const uint8_t name[18] = { 0, 0, 0, 0xfc, 0, 'T', 'E', 'S', 'T', ' ', 'T', 'V', 0x0a };
    static const uint8_t cta[] = { 0x02, 0x03, 18, 0x40,
                                   0x23, 0x09, 0x07, 0x07,              /* audio: LPCM, 2 channels, 32-48 kHz */
                                   0x83, 0x01, 0x00, 0x00,              /* speakers: front left and right */
                                   0x65, 0x03, 0x0c, 0x00, 0x10, 0x00 };/* HDMI vendor block, no AI */
    memset(edid, 0, sizeof(edid));
    memcpy(edid, head, sizeof(head));
    memcpy(edid + 72, name, sizeof(name));
    edid[126] = 1;
    checksum(edid);
    memcpy(edid + 128, cta, sizeof(cta));
    checksum(edid + 128);
}

static struct iaudio dev;
static uint32_t before[NREG];

/* The PC: pipe A to an HDMI monitor on DDI B, wells 1, 3 and 4 on, 148.5 MHz from DPLL0, CD clock 192 MHz */
static void reset(void)
{
    nregs = nlog = slept = 0;
    nak = dragging = false;
    vblank_runs = true;
    make_edid();
    *slot(IA_PWR_WELL_CTL2) = 0xf3;
    *slot(IA_DSSM) = 0x20;
    *slot(IA_SDEISR) = IA_SDE_HPD_DDI_B;
    *slot(IA_SHOTPLUG_CTL_DDI) = IA_HPD_ENABLE_B;
    *slot(IA_CDCLK_PLL_ENABLE) = IA_PLL_ON | 32;
    *slot(IA_CDCLK_CTL) = 2u << 22;
    *slot(IA_DPCLKA_CFGCR0) = 0;
    *slot(IA_PLL_ENABLE(0)) = IA_PLL_ON;
    *slot(IA_PLL_CFGCR0(0)) = 0x2000u << 10 | 371;
    *slot(IA_PLL_CFGCR1(0)) = 2u << 10 | 1u << 9 | 2u << 6 | 2u << 2;
    *slot(IA_TRANS_DDI_CTL(0)) = 0x90030100;
    *slot(IA_TRANS_CONF(0)) = 0xc0000024;
    *slot(IA_AUD_FREQ_CNTRL) = 0x8010;
    *slot(IA_AUD_CONFIG(0)) = 0x00100000;
    *slot(IA_AUD_M_CTS_ENABLE(0)) = IA_M_CTS_M_PROG_ENABLE;
    *slot(IA_AUD_PIN_ELD_CP_VLD) = 0x10 | IA_ELD_VALID(0);      /* transcoder B's bit is not ours to touch */
    *slot(IA_AUD_PIN_BUF_CTL) = 0;
    dev = (struct iaudio){ .host = { mock_rd, mock_wr, mock_delay, mock_sleep, mock_time } };
    for (int i = 0; i < nregs; i++) before[i] = regs[i].v;
}

static bool unchanged(void)
{
    static const uint32_t audio[] = { IA_AUD_FREQ_CNTRL, IA_AUD_CONFIG(0), IA_AUD_M_CTS_ENABLE(0),
                                      IA_AUD_PIN_ELD_CP_VLD, IA_AUD_PIN_BUF_CTL };
    for (unsigned k = 0; k < 5; k++)
        for (int i = 0; i < nregs; i++) if (regs[i].reg == audio[k] && regs[i].v != before[i]) return false;
    return true;
}

static bool wrote_only_gmbus(void)
{
    for (int i = 0; i < nlog; i++) if (wlog[i].reg != IA_GMBUS0 && wlog[i].reg != IA_GMBUS1) return false;
    return true;
}

static void test_info(void)
{
    SECTION("the monitor's ELD, read over GMBUS");
    reset();
    struct igd_audio_info info;
    CHECK(iaudio_info(&dev, &info) == 0);
    CHECK(info.port == 1 && info.pipe == 0 && info.hdmi);
    CHECK(info.eld_len == 32 && info.eld[2] == 7);
    CHECK(info.eld[0] == 0x10 && info.eld[4] == (3 << 5 | 7) && info.eld[5] == 1 << 4 && info.eld[7] == 1);
    CHECK(info.eld[16] == 0x1e && info.eld[17] == 0x6d && info.eld[18] == 0x34);
    CHECK(!memcmp(info.eld + 20, "TEST TV", 7));
    CHECK(info.eld[27] == 0x09 && info.eld[28] == 0x07);
    CHECK(hda_eld_takes_pcm(info.eld, info.eld_len));           /* what the sound driver asks of it */
    CHECK(wrote_only_gmbus() && *slot(IA_GMBUS0) == 0 && unchanged());

    SECTION("a monitor is read once; only the hot-plug pin makes it be read again");
    reset();
    CHECK(iaudio_check(&dev) == 0 && iaudio_connected(&dev) == 1 && !nlog);
    CHECK(iaudio_info(&dev, &info) == 0);
    int reads = nlog;
    for (int k = 0; k < 100; k++, clock_ms += 5000) CHECK(iaudio_info(&dev, &info) == 0 && info.eld_len == 32);
    CHECK(nlog == reads);
    *slot(IA_SDEISR) = 0;                           /* unplugged: said without touching the bus */
    CHECK(iaudio_connected(&dev) == 0 && iaudio_info(&dev, &info) == -C3_ENODEV && nlog == reads && !info.eld_len);
    *slot(IA_SDEISR) = IA_SDE_HPD_DDI_B;            /* plugged again: read again */
    CHECK(iaudio_info(&dev, &info) == 0 && nlog == 2 * reads);

    SECTION("the firmware left detection off: not known, and the monitor is still read once");
    reset();
    *slot(IA_SDEISR) = 0, *slot(IA_SHOTPLUG_CTL_DDI) = 0;
    CHECK(iaudio_connected(&dev) == -C3_EIO);
    CHECK(iaudio_info(&dev, &info) == 0);
    reads = nlog;
    CHECK(iaudio_info(&dev, &info) == 0 && nlog == reads);
    *slot(IA_SDEISR) = 0xffffffff;
    CHECK(iaudio_connected(&dev) == -C3_EIO);

    SECTION("a bad monitor: tries spaced over the first minute, then no more");
    reset();
    nak = true;
    uint32_t start = clock_ms;
    CHECK(iaudio_info(&dev, &info) == -C3_ENXIO);
    reads = nlog;
    CHECK(iaudio_info(&dev, &info) == -C3_ENXIO && nlog == reads);      /* not at once */
    unsigned tries = 1;
    uint32_t last = start;
    for (int k = 0; k < 600; k++) {                 /* asked every half second for five minutes */
        clock_ms += 500;
        int before = nlog;
        CHECK(iaudio_info(&dev, &info) == -C3_ENXIO);
        if (nlog != before) tries++, last = clock_ms;
    }
    CHECK(tries == IAUDIO_TRIES && last - start >= 60000 && last - start <= 66000);

    SECTION("a monitor that wakes slowly is found without a replug");
    reset();
    nak = true;
    CHECK(iaudio_info(&dev, &info) == -C3_ENXIO);
    for (int k = 0; k < 8; k++) { clock_ms += 500; iaudio_info(&dev, &info); }
    nak = false;
    int found = -1;
    for (int k = 0; k < 120 && found; k++) { clock_ms += 500; found = iaudio_info(&dev, &info); }
    CHECK(found == 0 && info.eld_len == 32);
    int after = nlog;
    clock_ms += 60000;
    CHECK(iaudio_info(&dev, &info) == 0 && nlog == after);

    SECTION("a monitor that never gets ready is given up in time");
    reset();
    dragging = true;
    uint32_t began = clock_ms;
    CHECK(iaudio_info(&dev, &info) == -C3_EIO);
    CHECK(clock_ms - began <= IAUDIO_EDID_MS + 200 && *slot(IA_GMBUS0) == 0);

    SECTION("a pin pair left selected does not stop the read");
    reset();
    *slot(IA_GMBUS0) = 5;
    CHECK(iaudio_info(&dev, &info) == 0 && *slot(IA_GMBUS0) == 0 && wrote_only_gmbus());

    SECTION("a monitor without sound, a broken or silent one, a bus in use");
    reset();
    edid[126] = 0;
    checksum(edid);
    CHECK(iaudio_info(&dev, &info) == -C3_ENOENT);
    reset();
    edid[40] ^= 1;
    CHECK(iaudio_info(&dev, &info) == -C3_EIO);
    CHECK(*slot(IA_GMBUS0) == 0);
    reset();
    nak = true;
    CHECK(iaudio_info(&dev, &info) == -C3_ENXIO);
    CHECK(wrote_only_gmbus() && *slot(IA_GMBUS0) == 0 && *slot(IA_GMBUS1) == 0);
    reset();
    *slot(IA_GMBUS2) = IA_GMBUS_ACTIVE;
    CHECK(iaudio_info(&dev, &info) == -C3_EBUSY && nlog == 0);
}

static void test_enable(void)
{
    SECTION("sound on: the writes and their order");
    reset();
    CHECK(iaudio_enable(&dev, 48000) == 0 && dev.on);
    static const uint32_t order[] = { IA_AUD_PIN_BUF_CTL, IA_AUD_PIN_ELD_CP_VLD, IA_AUD_PIN_ELD_CP_VLD,
                                      IA_AUD_CONFIG(0), IA_AUD_M_CTS_ENABLE(0) };
    CHECK(nlog == 5);
    for (int i = 0; i < 5 && i < nlog; i++) CHECK(wlog[i].reg == order[i]);
    CHECK(*slot(IA_AUD_PIN_BUF_CTL) == IA_PIN_BUF_ENABLE);
    CHECK(*slot(IA_AUD_PIN_ELD_CP_VLD) == (0x10 | IA_OUTPUT_ENABLE(0)));
    CHECK(*slot(IA_AUD_CONFIG(0)) == (0x00100000 | IA_CFG_CLOCK(9)));       /* 148.5 MHz, N and CTS automatic */
    CHECK(*slot(IA_AUD_M_CTS_ENABLE(0)) == 0);
    CHECK(slept >= 1);                                          /* a vertical blank was waited for */
    int n = nlog;
    CHECK(iaudio_enable(&dev, 48000) == 0 && nlog == n);

    SECTION("sound off puts back what was found");
    iaudio_disable(&dev);
    CHECK(!dev.on && unchanged() && !dev.refused);
    CHECK(wlog[n].reg == IA_AUD_PIN_ELD_CP_VLD);                /* presence detect goes first */
    n = nlog;
    iaudio_disable(&dev);
    CHECK(nlog == n);

    SECTION("the firmware value of the link timing that i915 replaces");
    reset();
    *slot(IA_AUD_FREQ_CNTRL) = IA_AUD_FREQ_TGL_BROKEN;
    for (int i = 0; i < nregs; i++) before[i] = regs[i].v;
    CHECK(iaudio_enable(&dev, 48000) == 0 && *slot(IA_AUD_FREQ_CNTRL) == IA_AUD_FREQ_GEN12);
    iaudio_disable(&dev);
    CHECK(unchanged());

    SECTION("no vertical blank: given up and undone");
    reset();
    vblank_runs = false;
    CHECK(iaudio_enable(&dev, 48000) == -C3_EIO && !dev.on && unchanged());

    SECTION("on and off many times: the same writes, and the registers as found");
    reset();
    for (int k = 0; k < 50; k++) {
        CHECK(iaudio_enable(&dev, 48000) == 0 && dev.on);
        iaudio_disable(&dev);
        CHECK(!dev.on && unchanged());
        nlog = 0;
    }
    CHECK(dev.cycles == 50 && !dev.refused);

    SECTION("the way down: off without sleeping");
    reset();
    CHECK(iaudio_enable(&dev, 48000) == 0);
    slept = 0;
    iaudio_halt(&dev);
    CHECK(!dev.on && unchanged() && slept == 0);
    iaudio_halt(&dev);
    CHECK(!dev.on);
}

/* Each of these states must be refused without one write */
static void refused(uint32_t reg, uint32_t v, int line)
{
    struct igd_audio_info info;
    reset();
    *slot(reg) = v;
    bool ok = iaudio_enable(&dev, 48000) == -C3_ENODEV && iaudio_info(&dev, &info) == -C3_ENODEV && !nlog;
    if (!ok) printf("  state of line %d\n", line);
    CHECK(ok);
}

static void test_refusals(void)
{
    SECTION("states that are refused");
    refused(IA_PWR_WELL_CTL2, 0x03, __LINE__);                  /* audio power well off */
    refused(IA_PWR_WELL_CTL2, 0xffffffff, __LINE__);
    refused(IA_DC_STATE_EN, 2, __LINE__);
    refused(IA_TRANS_DDI_CTL(0), 0x91030100, __LINE__);         /* DVI */
    refused(IA_TRANS_DDI_CTL(0), 0x92030100, __LINE__);         /* DisplayPort */
    refused(IA_TRANS_DDI_CTL(0), 0x88030100, __LINE__);         /* DDI A */
    refused(IA_TRANS_DDI_CTL(0), 0x90130100, __LINE__);         /* 10 bits per colour */
    refused(IA_TRANS_DDI_CTL(0), 0x10030100, __LINE__);         /* port off */
    refused(IA_TRANS_CONF(0), 0, __LINE__);
    refused(IA_CDCLK_PLL_ENABLE, IA_PLL_ON | 30, __LINE__);     /* 180 MHz */
    refused(IA_CDCLK_PLL_ENABLE, 0, __LINE__);
    refused(IA_DPCLKA_CFGCR0, IA_DPCLKA_B_OFF, __LINE__);
    refused(IA_DPCLKA_CFGCR0, 3u << IA_DPCLKA_B_SEL_SHIFT, __LINE__);
    refused(IA_PLL_ENABLE(0), 0, __LINE__);
    refused(IA_PLL_CFGCR0(0), 400, __LINE__);                   /* a clock audio has no value for */
    refused(IA_PLL_CFGCR1(0), 0, __LINE__);
    refused(IA_DSSM, 2u << 29, __LINE__);                       /* 38.4 MHz reference */

    SECTION("other rates are refused");
    reset();
    CHECK(iaudio_enable(&dev, 44100) == -C3_EINVAL && !nlog);
}

int main(void)
{
    test_info();
    test_enable();
    test_refusals();
    return test_end("hdmi_audio_test");
}
