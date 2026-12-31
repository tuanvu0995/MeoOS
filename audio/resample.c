/* Sample rate and channel conversion for playback streams: any rate from AUDIO_RATE_MIN to AUDIO_RATE, mono
 * or stereo, to AUDIO_RATE stereo. Part of the mixer core (mixer.h): no kernel dependency, integers only.
 *
 * Method: a polyphase filter. Every output frame is a weighted sum of the MIX_TAPS stream frames around its
 * position; the weights are a windowed sinc from a constant table (resample_tab.h, made by
 * tools/gen-resample.py) that has one row for each of 32 positions between two frames. The result of the two
 * rows next to the exact position is interpolated. The position advances by rate/AUDIO_RATE per output frame
 * and is kept as an exact fraction (frac/AUDIO_RATE), so the pitch does not drift. Streams never have a
 * higher rate than the output, so the one table (cut-off at half the stream's rate) serves every rate.
 * A stream already at AUDIO_RATE passes through bit-exact, and a constant level stays exactly that level
 * (every row sums to 1). Cost: the sum needs MIX_DELAY frames after the position, so a stream is delayed by
 * MIX_DELAY of its frames.
 *
 * When the ring is empty the filter is fed silence, which lets the last frames ring out instead of clicking,
 * and after MIX_DRY_DONE silent frames the stream adds nothing until new data arrives. */
#include "mixer.h"
#include "resample_tab.h"

_Static_assert(RS_TAPS == MIX_TAPS, "mixer.h and the generated table disagree");

/* 2^31 / AUDIO_RATE, rounded down: frac (0..AUDIO_RATE-1) * FRAC_Q15 >> 16 is the fraction in Q15 */
#define FRAC_Q15    44739u
#define SUB_BITS    (15 - RS_PHASE_BITS)        /* bits of the fraction between two rows of the table */

/* Move one source frame on: read it from the ring, or feed silence when the ring is empty. Every frame is
 * stored twice, MIX_TAPS apart, so the newest MIX_TAPS frames are always one unbroken run from hpos. */
static void advance(struct mix_stream *s)
{
    struct mix_ring *r = &s->ring;
    int16_t f[2] = { 0, 0 };
    if (r->count < s->channels) {
        if (s->dry == 0 && !s->draining && !s->flushing) s->xruns++;
        if (s->dry < MIX_DRY_DONE) s->dry++;
    } else {
        s->dry = 0;
        s->frames++;
        for (unsigned c = 0; c < s->channels; c++) {
            f[c] = r->buf[r->rd];
            if (++r->rd == r->cap) r->rd = 0;
        }
        r->count -= s->channels;
        if (s->flush_drop >= s->channels) s->flush_drop -= s->channels;
        if (s->channels == 1) f[1] = f[0];
    }
    s->hist[s->hpos][0] = s->hist[s->hpos + MIX_TAPS][0] = f[0];
    s->hist[s->hpos][1] = s->hist[s->hpos + MIX_TAPS][1] = f[1];
    if (++s->hpos == MIX_TAPS) s->hpos = 0;
}

/* One channel through one row of the table */
static int32_t fir(const int16_t (*h)[2], unsigned ch, const int16_t *row)
{
    int32_t acc = 1 << 13;                      /* rounds the Q14 result */
    for (unsigned k = 0; k < MIX_TAPS; k++) acc += row[k] * h[k][ch];
    return acc >> 14;
}

/* One channel at the position q (Q15) after the centre frame. The result can pass 16 bits a little. */
static int32_t interpolate(const int16_t (*h)[2], unsigned ch, uint32_t q)
{
    if (q == 0) return h[MIX_DELAY - 1][ch];
    const int16_t *row = rs_tab[q >> SUB_BITS];
    int32_t a = fir(h, ch, row), b = fir(h, ch, row + MIX_TAPS);
    return a + (((b - a) * (int32_t)(q & ((1u << SUB_BITS) - 1))) >> SUB_BITS);
}

void mix_resample(struct mix_stream *s, int32_t *acc, unsigned frames, int32_t gain)
{
    for (unsigned i = 0; i < frames; i++) {
        while (s->frac >= AUDIO_RATE) { s->frac -= AUDIO_RATE; advance(s); }
        uint32_t q = (s->frac * FRAC_Q15) >> 16;
        const int16_t (*h)[2] = (const int16_t (*)[2])&s->hist[s->hpos];
        int32_t l = interpolate(h, 0, q);
        int32_t r = s->channels == 1 ? l : interpolate(h, 1, q);
        acc[2 * i]     += (int32_t)(((int64_t)l * gain) >> 15);
        acc[2 * i + 1] += (int32_t)(((int64_t)r * gain) >> 15);
        s->frac += s->rate;
    }
}
