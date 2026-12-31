/* The kernel-free parts of the sound device files: see dsp_core.h. Tested on the host (tools/audio-test.sh). */
#include "dsp_core.h"
#include <string.h>

size_t dsp_join_write(struct dsp_join *j, unsigned frame, const void *data, size_t n, dsp_sink sink, void *ctx)
{
    const uint8_t *p = data;
    size_t used = 0;
    if (j->have) {                              /* finish the frame that was started */
        while (j->have < frame && used < n) j->part[j->have++] = p[used++];
        if (j->have < frame) return used;
        if (sink(ctx, j->part, frame) != frame) return used;    /* full: the joined frame waits here */
        j->have = 0;
    }
    size_t whole = (n - used) / frame * frame;
    size_t took = whole ? sink(ctx, p + used, whole) : 0;
    used += took;
    if (took < whole) return used;              /* full: the caller comes back with the rest */
    while (used < n) j->part[j->have++] = p[used++];            /* the start of the next frame */
    return used;
}

size_t dsp_split_read(struct dsp_join *j, unsigned frame, void *buf, size_t n, dsp_source source, void *ctx)
{
    uint8_t *p = buf;
    size_t got = 0;
    while (j->have && got < n) p[got++] = j->part[frame - j->have--];      /* the rest of the frame begun last time */
    size_t whole = (n - got) / frame * frame;
    if (whole) {
        size_t r = source(ctx, p + got, whole);
        got += r;
        if (r < whole) return got;
    }
    if (got || got == n || j->have) return got;     /* something was delivered: the caller comes back for more */
    /* less than one frame was asked for: fetch a whole one and hand out its first bytes */
    if (source(ctx, j->part, frame) != frame) return 0;
    j->have = (uint8_t)frame;
    while (j->have && got < n) p[got++] = j->part[frame - j->have--];
    return got;
}

size_t dsp_fragment_bytes(uint32_t arg)
{
    uint32_t shift = arg & 0xFFFF, count = arg >> 16;
    if (shift < 4 || shift > 17 || count == 0) return 0;
    if (count > (uint32_t)AUDIO_RING_MAX >> shift) return AUDIO_RING_MAX;    /* also "0x7fff: as many as you like" */
    return (size_t)count << shift;
}

size_t dsp_ring_grant(size_t wanted, size_t used)
{
    if (!wanted) wanted = AUDIO_RING_MIN;
    if (wanted < AUDIO_RING_MIN) wanted = AUDIO_RING_MIN;
    if (wanted > AUDIO_RING_MAX) wanted = AUDIO_RING_MAX;
    size_t left = used < AUDIO_RING_TOTAL ? AUDIO_RING_TOTAL - used : 0;
    if (wanted > left) wanted = left;
    wanted &= ~(size_t)4095;
    return wanted >= AUDIO_RING_MIN ? wanted : 0;
}

unsigned dsp_recheck(struct dsp_recorder *r, int n, dsp_allowed_fn allowed)
{
    unsigned lost = 0;
    for (int i = 0; i < n; i++) {
        if (!r[i].active || !r[i].sandboxed || r[i].revoked || allowed(r[i].name, r[i].uid)) continue;
        r[i].revoked = true;
        r[i].active = false;
        lost |= 1u << i;
    }
    return lost;
}

int dsp_vol_unpack(uint32_t v)
{
    int l = (int)(v & 0xFF), r = (int)(v >> 8 & 0xFF), m = l > r ? l : r;
    return m > 100 ? 100 : m;
}
