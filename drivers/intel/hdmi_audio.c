/* HDMI sound, the graphics side (hdmi_audio.h).
 *
 * The rules of this file:
 *   - Registers are written by wr() only, which refuses anything outside allowed(): two GMBUS registers for the
 *     EDID and five audio registers. tests/host/hdmi_audio_test.c records every write.
 *   - Nothing is written unless one transcoder drives an HDMI monitor on DDI B at 8 bits per colour, the audio
 *     power well is already on, the CD clock is high enough and the pixel clock is one the audio unit knows.
 *   - Every wait is bounded. Disabling, and every failure, puts back the values that were found.
 *   - Until sound has been on and off once, each write is logged first, so that a hang names it.
 *   - A refusal is logged once, however often the sound driver asks.
 *
 * The sequences follow Linux v6.12 (MIT, NOTICE.md): display/intel_audio.c (power, presence detect, timestamps),
 * display/intel_gmbus.c (index reads), display/intel_dpll_mgr.c and display/intel_cdclk.c (reading the clocks
 * back). Two things it does are left out on purpose: the ELD is not written into the hardware buffer (i915 hands
 * it to the sound driver, as igd_audio_info() does), and no codec wake signal is generated (the controller is out
 * of reset from boot and has already found the display codec). Their notices:
 *
 * Copyright (c) 2014 Intel Corporation (intel_audio.c)
 * Copyright (c) 2006 Dave Airlie <airlied@linux.ie>, Copyright (c) 2008,2010 Jesse Barnes (intel_gmbus.c)
 * SPDX-License-Identifier: MIT, Copyright (c) 2016-2022 Intel Corporation (intel_dpll_mgr.c, intel_cdclk.c)
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE. */
#include <string.h>
#include "kernel.h"
#include "c3os_syscall.h"
#include "hdmi_audio.h"
#include "hdmi_audio_regs.h"
#include "eld.h"

#define say(...)        kprintf("[igd-audio] " __VA_ARGS__)

#define DDC_EDID        0x50            /* the EDID's address on the DDC bus */
#define GMBUS_POLL_US   10
#define GMBUS_POLLS     5000            /* 50 ms for one status change */
#define FRAME_WAIT_MS   100
#define MIN_CDCLK_KHZ   192000          /* twice the 96 MHz link clock */

/* The pixel clock values AUD_CONFIG knows, in kHz; the index is the code. Faster clocks need HDMI 2.0 and fixed
 * N values, which this code does not have. */
static const uint32_t clocks[] = { 25175, 25200, 27000, 27027, 54000, 54054, 74176, 74250, 148352, 148500 };
#define CLOCK_SLACK_KHZ 10

struct route { int t, clock_code; uint32_t clock_khz, cdclk_khz; };

static uint32_t rd(struct iaudio *a, uint32_t reg) { return a->host.rd(reg); }

/* Every register this file may write */
static bool allowed(uint32_t reg)
{
    switch (reg) {
    case IA_GMBUS0: case IA_GMBUS1:
    case IA_AUD_FREQ_CNTRL: case IA_AUD_PIN_BUF_CTL: case IA_AUD_PIN_ELD_CP_VLD:
        return true;
    }
    for (int t = 0; t < 3; t++)
        if (reg == IA_AUD_CONFIG(t) || reg == IA_AUD_M_CTS_ENABLE(t)) return true;
    return false;
}

static void wr(struct iaudio *a, uint32_t reg, uint32_t v)
{
    if (!allowed(reg)) {
        a->refused++;
        say("BUG: write of 0x%08x to 0x%05x refused\n", (unsigned)v, (unsigned)reg);
        return;
    }
    a->host.wr(reg, v);
}

/* Write an audio register if the value differs, saying so first */
static void set(struct iaudio *a, const char *name, uint32_t reg, uint32_t v)
{
    uint32_t old = rd(a, reg);
    if (old == v) return;
    if (!a->cycles) say("write %s (0x%05x): 0x%08x -> 0x%08x\n", name, (unsigned)reg, (unsigned)old, (unsigned)v);
    wr(a, reg, v);
    (void)rd(a, reg);
}

/* ---- what the firmware left: reads only ---- */

static uint32_t wells(struct iaudio *a) { return rd(a, IA_PWR_WELL_CTL1) | rd(a, IA_PWR_WELL_CTL2); }

static uint32_t ref_khz(struct iaudio *a)
{
    uint32_t f = rd(a, IA_DSSM) >> 29;
    return f == 0 ? 24000 : f == 1 ? 19200 : f == 2 ? 38400 : 0;
}

static uint32_t cdclk_khz(struct iaudio *a)
{
    static const uint8_t half_divider[4] = { 2, 3, 4, 8 };
    uint32_t pll = rd(a, IA_CDCLK_PLL_ENABLE), ref = ref_khz(a);
    if ((pll & IA_PLL_ON) != IA_PLL_ON) return ref / 2;         /* the bypass clock */
    return (pll & 0xff) * ref / half_divider[rd(a, IA_CDCLK_CTL) >> 22 & 3];
}

/* The clock of DDI B in kHz from the PLL that feeds it; at 8 bits per colour it is the pixel clock. 0: unknown */
static uint32_t port_clock_khz(struct iaudio *a)
{
    uint32_t sel = rd(a, IA_DPCLKA_CFGCR0);
    unsigned n = sel >> IA_DPCLKA_B_SEL_SHIFT & 3;
    uint32_t ref = ref_khz(a);
    if ((sel & IA_DPCLKA_B_OFF) || n > 2 || (rd(a, IA_PLL_ENABLE(n)) & IA_PLL_ON) != IA_PLL_ON) return 0;
    if (ref != 24000 && ref != 19200) return 0;         /* at 38.4 MHz the fraction has a quirk of its own */

    uint32_t c0 = rd(a, IA_PLL_CFGCR0(n)), c1 = rd(a, IA_PLL_CFGCR1(n));
    unsigned pdiv = c1 >> 2 & 0xf, kdiv = c1 >> 6 & 7, qdiv = (c1 >> 9 & 1) ? c1 >> 10 & 0xff : 1;
    unsigned p = pdiv == 1 ? 2 : pdiv == 2 ? 3 : pdiv == 4 ? 5 : pdiv == 8 ? 7 : 0;
    unsigned k = kdiv == 1 ? 1 : kdiv == 2 ? 2 : kdiv == 4 ? 3 : 0;
    if (!p || !k || !qdiv) return 0;
    uint64_t dco = (uint64_t)(c0 & 0x3ff) * ref + (uint64_t)(c0 >> 10 & 0x7fff) * ref / 0x8000;
    return (uint32_t)(dco / (5u * p * k * qdiv));
}

static int refuse(struct iaudio *a, const char *why, uint32_t value)
{
    if (a->said != why) say("no sound over HDMI: %s (0x%x); it stays on the jacks\n", why, (unsigned)value);
    a->said = why;
    return -C3_ENODEV;
}

/* Can sound be turned on for what is on the screen? Reads only. */
static int find_route(struct iaudio *a, struct route *r)
{
    static const uint32_t trans_well[3] = { IA_PW1_STATE, IA_PW3_STATE, IA_PW4_STATE };
    uint32_t on = wells(a);
    if (on == 0xffffffffu || !(on & IA_PW3_STATE)) return refuse(a, "the audio power well is off", on);
    if (rd(a, IA_DC_STATE_EN) & 3) return refuse(a, "display power saving states are on", rd(a, IA_DC_STATE_EN));

    r->t = -1;
    uint32_t other = 0;                                 /* DDI_FUNC_CTL of an output that will not do */
    for (int t = 0; t < 3; t++) {
        if (!(on & trans_well[t])) continue;
        uint32_t ddi = rd(a, IA_TRANS_DDI_CTL(t));
        if (!(ddi & IA_DDI_ENABLE) || !(rd(a, IA_TRANS_CONF(t)) & IA_TRANS_ENABLE)) continue;
        if (IA_DDI_PORT(ddi) != 1 || IA_DDI_MODE(ddi) != 0 || IA_DDI_BPC(ddi) != 0) { other = ddi; continue; }
        r->t = t;
        break;
    }
    if (r->t < 0) return refuse(a, "no HDMI monitor on DDI B at 8 bits per colour; DDI_FUNC_CTL", other);

    r->cdclk_khz = cdclk_khz(a);
    if (r->cdclk_khz < MIN_CDCLK_KHZ) return refuse(a, "the CD clock is too low, in kHz", r->cdclk_khz);

    r->clock_khz = port_clock_khz(a);
    r->clock_code = -1;
    for (unsigned i = 0; i < sizeof(clocks) / sizeof(clocks[0]); i++)
        if (r->clock_khz + CLOCK_SLACK_KHZ >= clocks[i] && r->clock_khz <= clocks[i] + CLOCK_SLACK_KHZ) r->clock_code = (int)i;
    if (r->clock_code < 0) return refuse(a, "the pixel clock is not supported, in kHz", r->clock_khz);
    return 0;
}

/* ---- the EDID over GMBUS ---- */

/* Wait until one of 'bits' is set, or a NAK; or, with bits 0, until the bus is idle */
static int gmbus_wait(struct iaudio *a, uint32_t bits)
{
    for (unsigned i = 0; i < GMBUS_POLLS; i++) {
        if ((int32_t)(a->host.time_ms() - a->deadline) >= 0) break;     /* a monitor that drags its feet */
        uint32_t s = rd(a, IA_GMBUS2);
        if (s != 0xffffffffu) {
            if (!bits) { if (!(s & IA_GMBUS_ACTIVE)) return 0; }
            else if (s & IA_GMBUS_NAK) return -C3_ENXIO;
            else if (s & bits) return 0;
        }
        if (i < IAUDIO_SPIN_POLLS) a->host.delay_us(GMBUS_POLL_US);     /* a byte takes under 100 us */
        else a->host.sleep_ms(1);                                       /* a slow monitor holds no processor */
    }
    return -C3_EIO;
}

/* One 128-byte block at 'offset' of the EDID: an index write and a read in one cycle, then a stop */
static int gmbus_read_block(struct iaudio *a, unsigned offset, uint8_t *buf)
{
    wr(a, IA_GMBUS0, IA_GMBUS_PIN_DDI_B);                       /* 100 kHz */
    wr(a, IA_GMBUS1, IA_GMBUS_SW_RDY | IA_GMBUS_CYCLE_WAIT | IA_GMBUS_CYCLE_INDEX | IA_GMBUS_COUNT(EDID_BLOCK) |
                     IA_GMBUS_INDEX(offset) | IA_GMBUS_READ_FROM(DDC_EDID));
    int err = 0;
    for (unsigned i = 0; i < EDID_BLOCK && !err; i += 4) {
        err = gmbus_wait(a, IA_GMBUS_HW_RDY);
        if (err) break;
        uint32_t v = rd(a, IA_GMBUS3);
        for (unsigned k = 0; k < 4; k++) buf[i + k] = (uint8_t)(v >> (8 * k));
    }
    if (!err) err = gmbus_wait(a, IA_GMBUS_WAIT_PHASE);
    if (!err) {
        wr(a, IA_GMBUS1, IA_GMBUS_CYCLE_STOP | IA_GMBUS_SW_RDY);
        err = gmbus_wait(a, 0);
    } else {
        (void)gmbus_wait(a, 0);
        wr(a, IA_GMBUS1, IA_GMBUS_SW_CLR_INT);                  /* reset the controller: clears the NAK */
        wr(a, IA_GMBUS1, 0);
    }
    wr(a, IA_GMBUS0, 0);
    return err;
}

/* Read block 0 and, if there is one, the first extension. Returns the number of intact blocks or an error. */
static int read_edid(struct iaudio *a, uint8_t edid[2 * EDID_BLOCK])
{
    uint32_t bus = rd(a, IA_GMBUS0), status = rd(a, IA_GMBUS2);
    /* A pin pair left selected by the firmware is not a transfer: it is logged, not refused (i915 does not look) */
    if (bus && !a->cycles) say("GMBUS0 holds 0x%08x before a transfer\n", (unsigned)bus);
    if ((status & IA_GMBUS_ACTIVE) || rd(a, IA_GMBUS4) || (rd(a, IA_GMBUS5) & IA_GMBUS_2BYTE_INDEX)) {
        say("refused: the DDC bus is in use (GMBUS0 0x%08x, GMBUS2 0x%08x)\n", (unsigned)bus, (unsigned)status);
        return -C3_EBUSY;
    }
    unsigned blocks = 1;
    a->deadline = a->host.time_ms() + IAUDIO_EDID_MS;
    for (unsigned b = 0; b < blocks; b++) {
        int err = -C3_EIO;
        for (int attempt = 0; attempt < 2 && err; attempt++) {  /* a slow monitor may miss the first try */
            err = gmbus_read_block(a, b * EDID_BLOCK, edid + b * EDID_BLOCK);
            if (!err && !edid_block_ok(edid + b * EDID_BLOCK, !b)) err = -C3_EIO;
        }
        if (err) {
            say("EDID block %u: %s\n", b, err == -C3_ENXIO ? "no answer" : "read failed");
            if (!b) return err;
            return (int)b;
        }
        if (!b && edid[126]) blocks = 2;
    }
    return (int)blocks;
}

/* ---- the interface ---- */

int iaudio_check(struct iaudio *a)
{
    struct route r;
    int err = find_route(a, &r);
    if (!err) say("sound can be turned on: transcoder %c, pixel clock %u kHz, CD clock %u kHz\n", 'A' + r.t,
                  (unsigned)r.clock_khz, (unsigned)r.cdclk_khz);
    return err;
}

int iaudio_connected(struct iaudio *a)
{
    uint32_t live = rd(a, IA_SDEISR);
    if (live == 0xffffffffu) return -C3_EIO;
    if (live & IA_SDE_HPD_DDI_B) return 1;
    return rd(a, IA_SHOTPLUG_CTL_DDI) & IA_HPD_ENABLE_B ? 0 : -C3_EIO;
}

int iaudio_info(struct iaudio *a, struct igd_audio_info *out)
{
    static const uint32_t retry_ms[IAUDIO_TRIES - 1] = IAUDIO_RETRIES_MS;
    memset(out, 0, sizeof(*out));
    struct route r;
    int err = find_route(a, &r);
    if (err) { a->cached = false; return err; }
    int conn = iaudio_connected(a);
    if (conn == 0) { a->cached = false; return refuse(a, "no monitor is plugged into DDI B", 0); }

    if (a->cached && a->cached_t == r.t && a->cached_clock == r.clock_code && a->cached_conn == conn) {
        /* what was read stays; only a failed read is tried again, a few times */
        if (!a->cached_err) { *out = a->info; return 0; }
        if (a->tries >= IAUDIO_TRIES || a->host.time_ms() - a->cached_at < retry_ms[a->tries - 1]) return a->cached_err;
    } else a->tries = 0;

    uint8_t edid[2 * EDID_BLOCK];
    int blocks = read_edid(a, edid);
    memset(&a->info, 0, sizeof(a->info));
    err = blocks < 0 ? blocks : 0;
    if (!err) {
        a->info.eld_len = (uint8_t)eld_from_edid(edid, (unsigned)blocks, a->info.eld);
        if (!a->info.eld_len) err = -C3_ENOENT;
    }
    if (err == -C3_ENOENT) { refuse(a, "the monitor lists no audio format", 0); a->tries = IAUDIO_TRIES; }
    else if (err) refuse(a, "the monitor's EDID cannot be read", (uint32_t)-err);
    else {
        a->said = NULL;
        a->info.port = 1;                       /* DDI B */
        a->info.pipe = (uint8_t)r.t;
        a->info.hdmi = true;
        *out = a->info;
    }
    a->tries++;
    a->cached = true, a->cached_err = err, a->cached_t = r.t, a->cached_clock = r.clock_code, a->cached_conn = conn;
    a->cached_at = a->host.time_ms();
    return err;
}

static bool wait_frames(struct iaudio *a, int t, uint32_t frames, bool spin)
{
    uint32_t start = rd(a, IA_PIPE_FRMCNT(t));
    for (unsigned ms = 0; ms < FRAME_WAIT_MS; ms++) {
        if (rd(a, IA_PIPE_FRMCNT(t)) - start >= frames) return true;
        if (spin) a->host.delay_us(1000);
        else a->host.sleep_ms(1);
    }
    return false;
}

/* Put back what was found. Presence detect goes first, so that the sound side sees the monitor leave before
 * the clocks of its samples change. */
static void restore(struct iaudio *a, bool spin)
{
    int t = a->t;
    uint32_t mine = IA_ELD_VALID(t) | IA_OUTPUT_ENABLE(t);
    set(a, "AUD_PIN_ELD_CP_VLD", IA_AUD_PIN_ELD_CP_VLD, (rd(a, IA_AUD_PIN_ELD_CP_VLD) & ~mine) | (a->old_vld & mine));
    if (!wait_frames(a, t, 2, spin)) say("no vertical blank while turning sound off\n");
    set(a, "AUD_M_CTS_ENABLE", IA_AUD_M_CTS_ENABLE(t), a->old_m_cts);
    set(a, "AUD_CONFIG", IA_AUD_CONFIG(t), a->old_config);
    set(a, "AUD_PIN_BUF_CTL", IA_AUD_PIN_BUF_CTL, a->old_pin_buf);
    set(a, "AUD_FREQ_CNTRL", IA_AUD_FREQ_CNTRL, a->old_freq);
}

int iaudio_enable(struct iaudio *a, uint32_t rate_hz)
{
    if (rate_hz != 48000) return -C3_EINVAL;
    if (a->on) return 0;
    struct route r;
    int err = find_route(a, &r);
    if (err) return err;
    int t = r.t;

    a->t = t;
    a->old_freq = rd(a, IA_AUD_FREQ_CNTRL);
    a->old_pin_buf = rd(a, IA_AUD_PIN_BUF_CTL);
    a->old_vld = rd(a, IA_AUD_PIN_ELD_CP_VLD);
    a->old_config = rd(a, IA_AUD_CONFIG(t));
    a->old_m_cts = rd(a, IA_AUD_M_CTS_ENABLE(t));
    if (!a->cycles) say("turning sound on: transcoder %c, pixel clock %u kHz, CD clock %u kHz\n", 'A' + t, (unsigned)r.clock_khz,
        (unsigned)r.cdclk_khz);

    /* Audio power: the firmware's link timing unless it is the known bad one, and the pin buffers */
    if (a->old_freq == IA_AUD_FREQ_TGL_BROKEN) set(a, "AUD_FREQ_CNTRL", IA_AUD_FREQ_CNTRL, IA_AUD_FREQ_GEN12);
    set(a, "AUD_PIN_BUF_CTL", IA_AUD_PIN_BUF_CTL, a->old_pin_buf | IA_PIN_BUF_ENABLE);

    /* Presence detect, then the ELD marked invalid: the sound driver has it from igd_audio_info() */
    set(a, "AUD_PIN_ELD_CP_VLD", IA_AUD_PIN_ELD_CP_VLD, a->old_vld | IA_OUTPUT_ENABLE(t));
    if (!wait_frames(a, t, 1, false)) { err = -C3_EIO; goto undo; }
    set(a, "AUD_PIN_ELD_CP_VLD", IA_AUD_PIN_ELD_CP_VLD, rd(a, IA_AUD_PIN_ELD_CP_VLD) & ~IA_ELD_VALID(t));

    /* Timestamps: name the pixel clock and let the hardware compute N and CTS */
    set(a, "AUD_CONFIG", IA_AUD_CONFIG(t),
        (a->old_config & ~(IA_CFG_N_VALUE_INDEX | IA_CFG_CLOCK_MASK | IA_CFG_N_PROG_ENABLE)) | IA_CFG_CLOCK(r.clock_code));
    set(a, "AUD_M_CTS_ENABLE", IA_AUD_M_CTS_ENABLE(t), a->old_m_cts & ~(IA_M_CTS_M_PROG_ENABLE | IA_M_CTS_M_VALUE_INDEX));

    if (!(rd(a, IA_AUD_PIN_ELD_CP_VLD) & IA_OUTPUT_ENABLE(t))) { err = -C3_EIO; goto undo; }
    a->on = true;
    a->said = NULL;
    if (!a->cycles) say("sound is on\n");
    return 0;
undo:
    say("turning sound on failed: putting the registers back\n");
    restore(a, false);
    return err;
}

static void off(struct iaudio *a, bool spin)
{
    if (!a->on) return;
    restore(a, spin);
    a->on = false;
    if (!a->cycles++) say("sound is off\n");
}

void iaudio_disable(struct iaudio *a) { off(a, false); }

void iaudio_halt(struct iaudio *a) { off(a, true); }

/* ---- the log ---- */

static void show(struct iaudio *a, const char *name, uint32_t reg)
{
    say("  %-20s (0x%06x) 0x%08x\n", name, (unsigned)reg, (unsigned)rd(a, reg));
}
#define SHOW(reg)       show(a, &#reg[3], reg)           /* the name without "IA_" */

void iaudio_dump(struct iaudio *a)
{
    uint32_t on = wells(a);
    say("registers (reads only)\n");
    SHOW(IA_PWR_WELL_CTL1); SHOW(IA_PWR_WELL_CTL2); SHOW(IA_DC_STATE_EN); SHOW(IA_DSSM);
    SHOW(IA_CDCLK_CTL); SHOW(IA_CDCLK_PLL_ENABLE); SHOW(IA_DPCLKA_CFGCR0);
    for (int n = 0; n < 3; n++) {
        show(a, "PLL_ENABLE", IA_PLL_ENABLE(n));
        show(a, "PLL_CFGCR0", IA_PLL_CFGCR0(n));
        show(a, "PLL_CFGCR1", IA_PLL_CFGCR1(n));
    }
    say("  CD clock %u kHz, clock of DDI B %u kHz\n", (unsigned)cdclk_khz(a), (unsigned)port_clock_khz(a));
    SHOW(IA_SDEISR); SHOW(IA_SHOTPLUG_CTL_DDI);
    SHOW(IA_GMBUS0); SHOW(IA_GMBUS2); SHOW(IA_GMBUS4); SHOW(IA_GMBUS5);
    for (int t = 0; t < 3; t++) {
        static const uint32_t trans_well[3] = { IA_PW1_STATE, IA_PW3_STATE, IA_PW4_STATE };
        if (!(on & trans_well[t])) { say(" transcoder %c: power off\n", 'A' + t); continue; }
        say(" transcoder %c\n", 'A' + t);
        show(a, "TRANS_CONF", IA_TRANS_CONF(t));
        show(a, "TRANS_DDI_FUNC_CTL", IA_TRANS_DDI_CTL(t));
        show(a, "TRANS_HTOTAL", IA_TRANS_HTOTAL(t));
        show(a, "TRANS_VTOTAL", IA_TRANS_VTOTAL(t));
        show(a, "VIDEO_DIP_CTL", IA_VIDEO_DIP_CTL(t));
        if (!(on & IA_PW3_STATE)) continue;                     /* the audio registers live there */
        show(a, "AUD_CONFIG", IA_AUD_CONFIG(t));
        show(a, "AUD_MISC_CTRL", IA_AUD_MISC_CTRL(t));
        show(a, "AUD_M_CTS_ENABLE", IA_AUD_M_CTS_ENABLE(t));
        show(a, "AUD_DIG_CNVT", IA_AUD_DIG_CNVT(t));
        show(a, "AUD_DIP_ELD_CTRL", IA_AUD_DIP_ELD_CTRL(t));
    }
    if (!(on & IA_PW3_STATE)) return;
    SHOW(IA_AUD_PIN_BUF_CTL); SHOW(IA_AUD_PIN_ELD_CP_VLD); SHOW(IA_AUD_FREQ_CNTRL);
    SHOW(IA_AUD_PIPE_CONV_CFG); SHOW(IA_AUD_CHICKENBIT);
}
