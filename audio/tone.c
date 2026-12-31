/* Tone generator: an integer sine, the notes of the alert tones and the voice that plays them. Part of the
 * mixer core (mixer.h): no kernel dependency, no floating point, no table.
 *
 * Tones are made at AUDIO_RATE, mono, with a peak of MIX_TONE_AMP. Every note starts at phase 0 and has a
 * 5 ms linear fade at both ends, so notes do not click. */
#include "mixer.h"
#include <string.h>

#define RAMP    (AUDIO_RATE / 200)      /* frames of fade in and fade out: 5 ms */

static const struct tone_step notification[] = { { 880, 80 }, { 0, 30 }, { 1319, 160 } };
static const struct tone_step alarm[] = { { 988, 150 }, { 0, 100 }, { 988, 150 }, { 0, 100 }, { 988, 150 }, { 0, 600 } };
static const struct tone_step error[] = { { 392, 120 }, { 0, 40 }, { 262, 220 } };

const struct tone_step *tone_alert(int id, int *n)
{
    switch (id) {
    case AUDIO_ALERT_NOTIFICATION: *n = 3; return notification;
    case AUDIO_ALERT_ALARM:        *n = 6; return alarm;
    case AUDIO_ALERT_ERROR:        *n = 3; return error;
    }
    *n = 0;
    return NULL;
}

bool tone_rate_ok(uint32_t *last_ms, bool *any, uint32_t now_ms, uint32_t gap_ms)
{
    if (*any && (uint32_t)(now_ms - *last_ms) < gap_ms) return false;
    *any = true;
    *last_ms = now_ms;
    return true;
}

/* sin(2*pi * phase / 2^32) in Q15. The phase is folded to a quarter turn z in -1..1 and
 * sin(pi/2 * z) = z * (A - z^2 * (B - z^2 * C)), a fifth-order fit that is exact at 0 and 1; the error is
 * below 0.03% of full scale (checked by the host test). */
int32_t tone_sin(uint32_t phase)
{
    int32_t q = (int32_t)(phase >> 16);                 /* 0..65535 is one turn */
    int32_t z = (q < 16384 ? q : q < 49152 ? 32768 - q : q - 65536) * 2;   /* Q15, -32768..32768 */
    int32_t z2 = (z * z) >> 15;
    int32_t t = 20957 - ((z2 * 2286) >> 15);            /* B - z^2 * C */
    t = 51438 - ((z2 * t) >> 15);                       /* A - z^2 * (...) */
    return (z * t) >> 15;
}

static uint32_t phase_step(unsigned hz)
{
    return (uint32_t)(((uint64_t)hz << 32) / AUDIO_RATE);
}

void tone_sine(uint32_t *phase, unsigned hz, int amp, int16_t *mono, unsigned frames)
{
    uint32_t step = phase_step(hz);
    for (unsigned i = 0; i < frames; i++) {
        mono[i] = (int16_t)((tone_sin(*phase) * amp) >> 15);
        *phase += step;
    }
}

bool tone_render(struct tone_voice *v, int16_t *mono, unsigned frames)
{
    memset(mono, 0, frames * sizeof(*mono));
    unsigned i = 0;
    while (i < frames) {
        if (v->step >= v->nsteps) {
            if (!v->loop) return false;
            v->step = 0;
        }
        const struct tone_step *st = v->steps ? &v->steps[v->step] : &v->one;
        uint32_t len = (uint32_t)st->ms * (AUDIO_RATE / 1000);
        uint32_t ramp = len / 2 < RAMP ? len / 2 : RAMP;
        uint32_t step = phase_step(st->hz);
        for (; i < frames && v->pos < len; i++, v->pos++) {
            if (!st->hz) continue;
            uint32_t edge = v->pos < len - 1 - v->pos ? v->pos : len - 1 - v->pos;     /* distance to the nearer end */
            int32_t amp = edge >= ramp ? MIX_TONE_AMP : (int32_t)(MIX_TONE_AMP * edge / ramp);
            mono[i] = (int16_t)((tone_sin(v->phase) * amp) >> 15);
            v->phase += step;
        }
        if (v->pos >= len) { v->step++; v->pos = 0; v->phase = 0; }
    }
    return v->loop || v->step < v->nsteps;
}
