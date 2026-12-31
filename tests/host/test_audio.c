/* Host-side tests for the mixer core (audio/mixer.c, resample.c, tone.c): mixing and saturation, gains, the
 * resampler against an ideal sine, underrun, limits, ring buffers, capture sources and tones.
 * Run with tools/audio-test.sh (needs only the build machine's C compiler). The tests may use floating
 * point to judge the result; the code under test does not. */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <time.h>
#include "../../audio/mixer.h"

static int failed, checks;
#define CHECK(c) do { checks++; if (!(c)) { failed++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

#define PI 3.14159265358979323846
#define P  AUDIO_PERIOD_FRAMES

static struct mixer m;
static int16_t out[AUDIO_PERIOD_SAMPLES];

static int open_play(uint32_t rate, int channels)
{
    struct audio_format f = { rate, (uint8_t)channels };
    return mix_open(&m, false, &f, 0, malloc(AUDIO_RING_MAX), AUDIO_RING_MAX, 1);
}

static int open_cap(int channels, int source, int owner)
{
    struct audio_format f = { AUDIO_RATE, (uint8_t)channels };
    return mix_open(&m, true, &f, source, malloc(AUDIO_RING_MIN), AUDIO_RING_MIN, owner);
}

static void fresh(void)
{
    for (int h = 0; h < AUDIO_PLAY_MAX + AUDIO_CAP_MAX; h++) free(mix_close(&m, h));
    mix_init(&m);
    mix_set_output(&m, 100, false, 0);
}

/* Write 'frames' stereo frames with the constant values l, r */
static void write_const(int h, int16_t l, int16_t r, int frames)
{
    for (int i = 0; i < frames; i++) {
        int16_t f[2] = { l, r };
        CHECK(mix_write(&m, h, f, sizeof(f)) == sizeof(f));
    }
}

static void test_sine(void)
{
    double worst = 0;
    for (uint32_t i = 0; i < 65536; i++) {
        uint32_t ph = i << 16;
        double e = fabs(tone_sin(ph) / 32768.0 - sin(2 * PI * i / 65536.0));
        if (e > worst) worst = e;
    }
    printf("  tone_sin: largest error %.5f%% of full scale\n", worst * 100);
    CHECK(worst < 0.0003);
    CHECK(tone_sin(0) == 0 && tone_sin(0x40000000u) == 32767 && tone_sin(0xC0000000u) == -32767);
}

static void test_mix_and_saturation(void)
{
    fresh();
    int a = open_play(AUDIO_RATE, 2), b = open_play(AUDIO_RATE, 2);
    write_const(a, 1000, -500, P);
    write_const(b, 2000, -700, P);
    mix_render(&m, out, P);
    CHECK(out[0] == 0 && out[2] == 0);                          /* the resampler's delay of MIX_DELAY frames */
    CHECK(out[2 * MIX_DELAY] == 3000 && out[2 * MIX_DELAY + 1] == -1200);
    CHECK(out[2 * (P - 1)] == 3000 && out[2 * (P - 1) + 1] == -1200);
    CHECK(m.clipped == 0);

    /* every stream at once, loud: the sum must stop at the limits, not wrap around */
    fresh();
    for (int i = 0; i < AUDIO_PLAY_MAX; i++) {
        int h = open_play(AUDIO_RATE, 2);
        CHECK(h == i);
        write_const(h, 20000, -20000, P);
    }
    mix_render(&m, out, P);
    CHECK(out[2 * 10] == 32767 && out[2 * 10 + 1] == -32768);
    CHECK(m.clipped > 0);
    /* the limit is applied after the master volume: 16 * 20000 at volume 10 (gain 0.01) fits again */
    for (int i = 0; i < AUDIO_PLAY_MAX; i++) write_const(i, 20000, -20000, P);
    mix_set_output(&m, 10, false, 0);
    mix_render(&m, out, P);
    int expect = (int)(((int64_t)16 * 20000 * mix_volume_q15(10)) >> 15);
    CHECK(out[2 * 100] == expect && out[2 * 100 + 1] == -expect - 1);   /* the shift rounds down */
}

static void test_gain(void)
{
    CHECK(mix_volume_q15(100) == MIX_UNITY && mix_volume_q15(0) == 0 && mix_volume_q15(50) == MIX_UNITY / 4);
    CHECK(mix_volume_q15(-5) == 0 && mix_volume_q15(500) == MIX_UNITY);

    fresh();
    int a = open_play(AUDIO_RATE, 2);
    write_const(a, 10000, 10000, 6 * P);
    mix_render(&m, out, P);
    CHECK(out[20] == 10000 && out[21] == 10000);                /* unity is bit-exact */
    CHECK(mix_set_gain(&m, a, 50) == 0 && mix_set_gain(&m, 99, 50) == AUDIO_E_INVAL);
    mix_render(&m, out, P);
    CHECK(out[20] == 2500 && out[21] == 2500);                  /* stream gain */
    mix_set_output(&m, 50, false, 0);
    mix_render(&m, out, P);
    CHECK(out[20] == 625 && out[21] == 625);                    /* times master volume */
    mix_set_output(&m, 100, false, 25);
    mix_render(&m, out, P);
    CHECK(out[20] == 1250 && out[21] == 2500);                  /* balance to the right: left at half */
    mix_set_output(&m, 100, false, -50);
    mix_render(&m, out, P);
    CHECK(out[20] == 2500 && out[21] == 0);                     /* fully left */
    mix_set_output(&m, 100, true, 0);
    mix_render(&m, out, P);
    CHECK(out[20] == 0 && out[21] == 0);                        /* mute */
    CHECK(m.play[a].ring.count == 0);                           /* a muted stream still plays (and empties) */
}

/* Play a sine of 'hz' through a stream of 'rate' and compare the output with the ideal sine at 48 kHz.
 * Returns the largest error as a fraction of the amplitude; *freq and *amp receive what was measured. */
static double resample_sine(uint32_t rate, int channels, double hz, double *freq, double *amp)
{
    const double A = 20000;
    fresh();
    int h = open_play(rate, channels);
    uint32_t n = 0;                                             /* source frames written */
    double worst = 0, sumsq = 0;
    int crossings = 0, count = 0, first = -1, last = -1;
    int16_t prev = 0;
    for (int period = 0; period < 100; period++) {              /* one second */
        while (m.play[h].ring.cap - m.play[h].ring.count >= 2) {
            int16_t f[2];
            f[0] = (int16_t)lrint(A * sin(2 * PI * hz * n / rate));
            f[1] = (int16_t)(channels == 2 ? -f[0] / 2 : 0);    /* stereo: the right channel differs */
            mix_write(&m, h, f, channels * sizeof(int16_t));
            n++;
        }
        mix_render(&m, out, P);
        for (int i = 0; i < P; i++) {
            int k = period * P + i;
            if (k < (MIX_TAPS + 2) * AUDIO_RATE / (int)rate) { prev = out[2 * i]; continue; }   /* the sine starts from silence */
            double want = A * sin(2 * PI * hz * ((double)k / AUDIO_RATE - (double)MIX_DELAY / rate));
            double e = fabs(out[2 * i] - want) / A;
            if (e > worst) worst = e;
            double wr = channels == 2 ? -want / 2 : want;
            e = fabs(out[2 * i + 1] - wr) / A;
            if (e > worst) worst = e;
            if (prev < 0 && out[2 * i] >= 0) { if (first < 0) first = k; last = k; crossings++; }
            prev = out[2 * i];
            sumsq += (double)out[2 * i] * out[2 * i];
            count++;
        }
    }
    *freq = (double)(crossings - 1) * AUDIO_RATE / (last - first);
    *amp = sqrt(2 * sumsq / count) / A;
    CHECK(m.play[h].xruns == 0);
    return worst;
}

static void test_resampler(void)
{
    /* max_err: largest difference from the ideal sine at any sample, as a share of the amplitude */
    static const struct { uint32_t rate; int ch; double hz, max_err; } cases[] = {
        { 44100, 1, 1000,  0.0005 },    /* CD rate, mono to stereo */
        { 44100, 2, 5000,  0.0005 },
        { 44100, 2, 10000, 0.0005 },
        { 44100, 1, 15000, 0.001 },     /* two thirds of the stream's limit: still clean */
        { 8000,  1, 440,   0.0005 },    /* telephone rate, mono to stereo */
        { 8000,  1, 2000,  0.0005 },
        { 8000,  1, 3000,  0.02 },      /* three quarters of the limit: the filter's slope begins */
        { 22050, 2, 1000,  0.0005 },
        { 48000, 2, 1000,  0.0001 },    /* same rate: exact */
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        double freq, amp;
        double e = resample_sine(cases[i].rate, cases[i].ch, cases[i].hz, &freq, &amp);
        printf("  resample %5u Hz %s, %5.0f Hz sine: error %.4f%% (%.1f dB), measured %.2f Hz, amplitude %.4f\n",
               (unsigned)cases[i].rate, cases[i].ch == 1 ? "mono  " : "stereo", cases[i].hz, e * 100, 20 * log10(e),
               freq, amp);
        CHECK(e < cases[i].max_err);
        CHECK(fabs(freq - cases[i].hz) < cases[i].hz * 0.0001);
        CHECK(fabs(amp - 1) < cases[i].max_err);
    }

    /* 48 kHz passes through bit-exact, MIX_DELAY frames later, across many ring wrap-arounds and with
     * writes of odd sizes */
    fresh();
    int h = open_play(AUDIO_RATE, 2);
    uint32_t w = 0, seed = 1, bad = 0;
    for (uint32_t period = 0; period < 400; period++) {
        uint32_t chunk = P + seed % 300;
        seed = seed * 1103515245u + 12345u;
        for (uint32_t i = 0; i < chunk && m.play[h].ring.count < m.play[h].ring.cap; i++, w++) {
            int16_t f[2] = { (int16_t)(w * 7919u), (int16_t)(w * 104729u) };
            mix_write(&m, h, f, sizeof(f));
        }
        mix_render(&m, out, P);
        for (uint32_t i = 0; i < P; i++) {
            uint32_t k = period * P + i;                        /* output frame k is source frame k - MIX_DELAY */
            if (k < MIX_DELAY) continue;
            k -= MIX_DELAY;
            if (out[2 * i] != (int16_t)(k * 7919u) || out[2 * i + 1] != (int16_t)(k * 104729u)) bad++;
        }
    }
    CHECK(bad == 0 && m.play[h].xruns == 0 && m.clipped == 0);
    CHECK(w > 5 * m.play[h].ring.cap / 2);                      /* the ring wrapped around several times */
}

static void test_underrun(void)
{
    fresh();
    int h = open_play(AUDIO_RATE, 2);
    mix_render(&m, out, P);                                     /* opened, nothing written yet */
    CHECK(m.play[h].xruns == 0 && mix_idle(&m, h));
    write_const(h, 8000, 8000, 100);
    CHECK(!mix_idle(&m, h));
    mix_render(&m, out, P);
    CHECK(out[2 * 50] == 8000);
    CHECK(out[2 * (100 + MIX_DELAY - 1)] == 8000);              /* the last frame written */
    for (int i = 100 + MIX_DELAY + 2; i < P; i++) CHECK(out[2 * i] == 0 && out[2 * i + 1] == 0);  /* silence */
    CHECK(m.play[h].xruns == 1);
    CHECK(m.play[h].frames == 100);
    mix_render(&m, out, P);
    mix_render(&m, out, P);
    CHECK(m.play[h].xruns == 1 && mix_idle(&m, h));             /* one gap counts once */
    CHECK(out[0] == 0 && out[2 * (P - 1)] == 0);
    write_const(h, 8000, 8000, 100);                            /* sound comes back */
    mix_render(&m, out, P);
    CHECK(out[2 * 50] == 8000 && m.play[h].xruns == 2);
    /* the end of a stream that was drained is not an underrun */
    write_const(h, 8000, 8000, 100);
    mix_drain(&m, h);
    mix_render(&m, out, P);
    CHECK(m.play[h].xruns == 2 && mix_idle(&m, h));
    /* a stream at 8 kHz fades to silence within MIX_DRY_DONE of its own frames */
    fresh();
    h = open_play(8000, 1);
    int16_t s = 8000;
    for (int i = 0; i < 40; i++) mix_write(&m, h, &s, sizeof(s));
    mix_render(&m, out, P);                                     /* 40 frames at 8 kHz are 240 output frames */
    CHECK(out[2 * 100] == 8000 && out[2 * 100 + 1] == 8000);
    for (int i = 240 + 6 * MIX_DRY_DONE; i < P; i++) CHECK(out[2 * i] == 0);
    CHECK(m.play[h].xruns == 1);
}

/* Write 'frames' stereo frames that count up from *n: every frame can be recognized in the output */
static void write_count(int h, uint32_t *n, int frames)
{
    for (int i = 0; i < frames; i++, (*n)++) {
        int16_t f[2] = { (int16_t)(*n % 30000), (int16_t)(*n % 30000) };
        CHECK(mix_write(&m, h, f, sizeof(f)) == sizeof(f));
    }
}

static void test_pause_flush_position(void)
{
    fresh();
    int h = open_play(AUDIO_RATE, 2);
    uint64_t played = 99;
    uint32_t queued = 99, n = 0;
    CHECK(mix_position(&m, h, &played, &queued) == 0 && played == 0 && queued == 0);
    CHECK(mix_position(&m, 99, &played, &queued) == AUDIO_E_INVAL && mix_pause(&m, 99, true) == AUDIO_E_INVAL
          && mix_flush(&m, 99) == AUDIO_E_INVAL);

    /* position: frames taken and frames still queued */
    write_const(h, 8000, 8000, 3 * P);
    CHECK(mix_position(&m, h, &played, &queued) == 0 && played == 0 && queued == 3 * P);
    mix_render(&m, out, P);
    CHECK(mix_position(&m, h, &played, NULL) == 0 && played == P);
    CHECK(mix_position(&m, h, NULL, &queued) == 0 && queued == 2 * P);
    CHECK(out[2 * (P - 1)] == 8000);

    /* pause: fades to silence within 5 ms, never louder on the way, then keeps its buffer */
    CHECK(mix_pause(&m, h, true) == 0);
    mix_render(&m, out, P);
    CHECK(out[0] < 8000 && out[0] > 7900);
    bool falling = true;
    for (int i = 1; i < P; i++) if (out[2 * i] > out[2 * (i - 1)] || out[2 * i] < 0) falling = false;
    CHECK(falling);
    CHECK(out[2 * 120] > 3000 && out[2 * 120] < 5000);          /* half way after 2.5 ms */
    CHECK(out[2 * 240] == 0 && out[2 * (P - 1)] == 0);
    mix_position(&m, h, &played, &queued);
    CHECK(played == P + 240 && queued == 2 * P - 240);          /* the frames of the fade were played, softly */
    for (int i = 0; i < 5; i++) mix_render(&m, out, P);
    mix_position(&m, h, &played, &queued);
    CHECK(played == P + 240 && queued == 2 * P - 240);          /* nothing moves while paused */
    CHECK(out[0] == 0 && out[2 * (P - 1)] == 0 && m.play[h].xruns == 0 && !mix_idle(&m, h));

    /* resume: fades in and continues; no underrun was counted */
    CHECK(mix_pause(&m, h, false) == 0);
    mix_render(&m, out, P);
    CHECK(out[0] > 0 && out[0] < 100 && out[2 * 239] > 7900 && out[2 * 240] == 8000 && out[2 * (P - 1)] == 8000);
    CHECK(m.play[h].xruns == 0);

    /* nothing is lost over a pause: a counting signal continues with the next number */
    fresh();
    h = open_play(AUDIO_RATE, 2);
    write_count(h, &n, 6 * P);
    mix_render(&m, out, P);
    CHECK(out[2 * (P - 1)] == P - 1 - MIX_DELAY);
    mix_pause(&m, h, true);
    mix_render(&m, out, P);
    mix_render(&m, out, P);
    mix_pause(&m, h, false);
    mix_render(&m, out, P);                                     /* 240 frames went into each fade */
    CHECK(out[2 * (P - 1)] == P + 240 + P - 1 - MIX_DELAY);
    mix_render(&m, out, P);
    CHECK(out[0] == P + 240 + P - MIX_DELAY);

    /* flush: the old sound fades out, what was queued is dropped, what is written afterwards plays */
    fresh();
    h = open_play(AUDIO_RATE, 2);
    write_const(h, 8000, 8000, 8 * P);
    mix_render(&m, out, P);
    CHECK(mix_flush(&m, h) == 0);
    mix_position(&m, h, &played, &queued);
    CHECK(played == P && queued == 0);                          /* the old data no longer counts as queued */
    write_const(h, -6000, -6000, 2 * P);                        /* the sound after the seek */
    mix_position(&m, h, NULL, &queued);
    CHECK(queued == 2 * P);
    mix_render(&m, out, P);
    CHECK(out[0] > 7900 && out[2 * 120] > 3000 && out[2 * 239] >= 0 && out[2 * 239] < 100);     /* old, fading out */
    bool no_click = true;
    for (int i = 1; i < P; i++) if (abs(out[2 * i] - out[2 * (i - 1)]) > 100) no_click = false;
    CHECK(no_click);                                            /* no step larger than the fade makes */
    CHECK(out[2 * 250] <= 0 && out[2 * (P - 1)] < -5000);       /* new, fading in */
    mix_render(&m, out, P);
    CHECK(out[2 * 20] == -6000 && out[2 * (P - 1)] == -6000);   /* fade out, the resampler's delay, fade in: 488 frames */
    mix_position(&m, h, &played, &queued);
    CHECK(played + queued == P + 240 + 2 * P);                  /* 7 * P - 240 old frames were dropped unplayed */
    CHECK(m.play[h].xruns == 0 && m.play[h].ring.count == queued * 2);

    /* flush of a paused stream needs no fade: the buffer is empty at once, and it stays paused */
    fresh();
    h = open_play(44100, 1);
    int16_t v = 5000;
    for (int i = 0; i < 4000; i++) mix_write(&m, h, &v, sizeof(v));
    mix_render(&m, out, P);
    mix_pause(&m, h, true);
    mix_render(&m, out, P);
    CHECK(mix_flush(&m, h) == 0 && m.play[h].ring.count == 0 && !m.play[h].flushing && m.play[h].paused);
    mix_render(&m, out, P);
    CHECK(out[2 * 100] == 0 && mix_idle(&m, h) && m.play[h].xruns == 0);
    mix_pause(&m, h, false);
    for (int i = 0; i < 4000; i++) mix_write(&m, h, &v, sizeof(v));
    mix_render(&m, out, P);
    CHECK(out[2 * (P - 1)] == 5000);
    /* flush with nothing written, and on a capture stream */
    fresh();
    h = open_play(AUDIO_RATE, 2);
    CHECK(mix_flush(&m, h) == 0 && mix_idle(&m, h));
    write_const(h, 100, 100, P);
    mix_render(&m, out, P);
    CHECK(out[2 * (P - 1)] == 100 && m.play[h].xruns == 0);
    int c = open_cap(1, AUDIO_SRC_TEST, 1);
    CHECK(mix_flush(&m, c) == AUDIO_E_INVAL && mix_pause(&m, c, true) == AUDIO_E_INVAL);
    /* a capture stream's position: frames captured and frames waiting */
    mix_render(&m, out, P);
    CHECK(mix_position(&m, c, &played, &queued) == 0 && played == P && queued == P);
}

static void test_revoke(void)
{
    fresh();
    static int16_t in[AUDIO_PERIOD_SAMPLES], got[4 * AUDIO_PERIOD_SAMPLES];
    int owners[4];
    for (int i = 0; i < AUDIO_PERIOD_SAMPLES; i++) in[i] = 1234;
    int a = open_cap(1, AUDIO_SRC_DEVICE, 11), b = open_cap(2, AUDIO_SRC_DEVICE, 12), t = open_cap(1, AUDIO_SRC_TEST, 13);
    mix_set_input(&m, 100);
    mix_capture(&m, AUDIO_SRC_DEVICE, in, P);
    mix_render(&m, out, P);
    CHECK(mix_wants_capture(&m) && mix_mic_owners(&m, owners, 4) == 2);
    /* a's permission is withdrawn: what it had buffered is gone, it gets nothing more, it is no microphone user */
    CHECK(mix_revoke(&m, a) == 0);
    CHECK(mix_read(&m, a, got, sizeof(got)) == 0);
    mix_capture(&m, AUDIO_SRC_DEVICE, in, P);
    CHECK(mix_read(&m, a, got, sizeof(got)) == 0);
    CHECK(mix_read(&m, b, got, sizeof(got)) == 2 * P * 2 * sizeof(int16_t) && got[0] == 1234);     /* b is untouched */
    CHECK(mix_wants_capture(&m) && mix_mic_owners(&m, owners, 4) == 1 && owners[0] == 12);
    CHECK(mix_stream(&m, a) != NULL);                           /* the slot stays taken until the close */
    CHECK(open_cap(1, AUDIO_SRC_TEST, 14) == AUDIO_PLAY_MAX + 3);
    /* the test source can be revoked too: it stops keeping the device running */
    CHECK(mix_revoke(&m, t) == 0 && mix_revoke(&m, AUDIO_PLAY_MAX + 3) == 0);
    mix_render(&m, out, P);
    CHECK(mix_read(&m, t, got, sizeof(got)) == 0 && !mix_wants_play(&m));
    CHECK(mix_revoke(&m, b) == 0 && !mix_wants_capture(&m) && mix_mic_owners(&m, owners, 4) == 0);
    int p = open_play(AUDIO_RATE, 2);
    CHECK(mix_revoke(&m, p) == AUDIO_E_INVAL && mix_revoke(&m, 99) == AUDIO_E_INVAL);
    /* a stream cannot be opened in the revoked state */
    struct audio_format f = { AUDIO_RATE, 1 };
    static int16_t buf[AUDIO_RING_MIN / 2];
    free(mix_close(&m, a));
    CHECK(mix_open(&m, true, &f, MIX_SRC_NONE, buf, AUDIO_RING_MIN, 1) == AUDIO_E_INVAL);
}

static void test_limits(void)
{
    fresh();
    struct audio_format ok = { 44100, 2 }, f;
    static int16_t buf[AUDIO_RING_MAX / 2];
    for (int i = 0; i < AUDIO_PLAY_MAX; i++) CHECK(open_play(8000 + 2500 * (uint32_t)i, 1 + i % 2) == i);
    CHECK(mix_open(&m, false, &ok, 0, buf, AUDIO_RING_MIN, 1) == AUDIO_E_BUSY);
    free(mix_close(&m, 5));
    CHECK(mix_stream(&m, 5) == NULL && mix_close(&m, 5) == NULL);
    CHECK(open_play(48000, 2) == 5);                            /* the free slot is used again */
    for (int i = 0; i < AUDIO_CAP_MAX; i++) CHECK(open_cap(1, AUDIO_SRC_TEST, 1) == AUDIO_PLAY_MAX + i);
    static int16_t spare[AUDIO_RING_MIN / 2];                   /* refused: not from open_cap, it would leak */
    struct audio_format one = { AUDIO_RATE, 1 };
    CHECK(mix_open(&m, true, &one, AUDIO_SRC_TEST, spare, AUDIO_RING_MIN, 1) == AUDIO_E_BUSY);

    fresh();
    f = ok; f.rate = 7999;      CHECK(mix_open(&m, false, &f, 0, buf, AUDIO_RING_MIN, 1) == AUDIO_E_INVAL);
    f = ok; f.rate = 48001;     CHECK(mix_open(&m, false, &f, 0, buf, AUDIO_RING_MIN, 1) == AUDIO_E_INVAL);
    f = ok; f.channels = 0;     CHECK(mix_open(&m, false, &f, 0, buf, AUDIO_RING_MIN, 1) == AUDIO_E_INVAL);
    f = ok; f.channels = 3;     CHECK(mix_open(&m, false, &f, 0, buf, AUDIO_RING_MIN, 1) == AUDIO_E_INVAL);
    CHECK(mix_open(&m, false, &ok, 0, buf, AUDIO_RING_MIN - 1, 1) == AUDIO_E_INVAL);
    CHECK(mix_open(&m, false, &ok, 0, buf, AUDIO_RING_MAX + 1, 1) == AUDIO_E_INVAL);
    CHECK(mix_open(&m, false, &ok, 0, NULL, AUDIO_RING_MIN, 1) == AUDIO_E_INVAL);
    CHECK(mix_open(&m, false, NULL, 0, buf, AUDIO_RING_MIN, 1) == AUDIO_E_INVAL);
    CHECK(mix_open(&m, true, &ok, AUDIO_SRC_TEST, buf, AUDIO_RING_MIN, 1) == AUDIO_E_INVAL);   /* capture is 48 kHz only */
    f = ok; f.rate = AUDIO_RATE;
    CHECK(mix_open(&m, true, &f, AUDIO_SRC_COUNT, buf, AUDIO_RING_MIN, 1) == AUDIO_E_INVAL);
    CHECK(mix_open(&m, true, &f, -1, buf, AUDIO_RING_MIN, 1) == AUDIO_E_INVAL);

    /* a full ring takes no more, and only whole frames are taken */
    int h = mix_open(&m, false, &ok, 0, buf, AUDIO_RING_MIN, 1);
    static int16_t data[AUDIO_RING_MAX];
    CHECK(h == 0 && mix_write(&m, h, data, 7) == 4);
    CHECK(mix_write(&m, h, data, sizeof(data)) == AUDIO_RING_MIN - 4);
    CHECK(mix_write(&m, h, data, 4) == 0);
    CHECK(mix_read(&m, h, data, 4) == 0);                       /* wrong kind of stream */
    CHECK(mix_write(&m, -1, data, 4) == 0 && mix_write(&m, 99, data, 4) == 0);
    mix_close(&m, h);
}

static void test_capture(void)
{
    fresh();
    static int16_t got[AUDIO_RATE];
    /* the test source: 440 Hz at half of full scale, mono */
    int t = open_cap(1, AUDIO_SRC_TEST, 7);
    CHECK(mix_wants_play(&m) && !mix_wants_capture(&m));
    size_t n = 0;
    for (int i = 0; i < 100; i++) {
        mix_render(&m, out, P);
        n += mix_read(&m, t, got + n, (AUDIO_RATE - n) * sizeof(int16_t)) / sizeof(int16_t);
    }
    CHECK(n == AUDIO_RATE);
    int crossings = 0, peak = 0;
    for (size_t i = 1; i < n; i++) {
        if (got[i - 1] < 0 && got[i] >= 0) crossings++;
        if (abs(got[i]) > peak) peak = abs(got[i]);
    }
    CHECK(crossings >= 439 && crossings <= 441);
    CHECK(peak > MIX_TONE_AMP - 20 && peak <= MIX_TONE_AMP);
    CHECK(mix_mic_owners(&m, NULL, 0) == 0);                    /* not a microphone */

    /* the monitor hears exactly what is played, after the master volume */
    int mon = open_cap(2, AUDIO_SRC_MONITOR, 7), p = open_play(AUDIO_RATE, 2);
    mix_set_output(&m, 50, false, 0);
    write_const(p, 12000, -4000, P);
    mix_render(&m, out, P);
    static int16_t heard[AUDIO_PERIOD_SAMPLES];
    CHECK(mix_read(&m, mon, heard, sizeof(heard)) == sizeof(heard));
    CHECK(!memcmp(heard, out, sizeof(heard)) && heard[20] == 3000 && heard[21] == -1000);

    /* the device input: input volume, mono mix-down, owners, and a full ring drops whole periods */
    int owners[8];
    int d1 = open_cap(1, AUDIO_SRC_DEVICE, 11), d2 = open_cap(2, AUDIO_SRC_DEVICE, 12);
    CHECK(mix_wants_capture(&m));
    CHECK(mix_mic_owners(&m, owners, 8) == 2 && owners[0] == 11 && owners[1] == 12);
    CHECK(mix_mic_owners(&m, owners, 1) == 1);
    static int16_t in[AUDIO_PERIOD_SAMPLES];
    for (int i = 0; i < P; i++) { in[2 * i] = 8000; in[2 * i + 1] = 4000; }
    mix_set_input(&m, 100);
    mix_capture(&m, AUDIO_SRC_DEVICE, in, P);
    mix_set_input(&m, 50);
    mix_capture(&m, AUDIO_SRC_DEVICE, in, P);
    CHECK(mix_read(&m, d1, got, P * 2 * sizeof(int16_t)) == P * 2 * sizeof(int16_t));
    CHECK(got[0] == 6000 && got[P - 1] == 6000 && got[P] == 1500);
    CHECK(mix_read(&m, d2, got, 4) == 4 && got[0] == 8000 && got[1] == 4000);
    CHECK(mix_write(&m, d1, in, 4) == 0);                       /* wrong kind of stream */
    int periods_fit = (AUDIO_RING_MIN / 2) / P;                 /* d1 is mono: one sample per frame */
    for (int i = 0; i < periods_fit + 3; i++) mix_capture(&m, AUDIO_SRC_DEVICE, in, P);
    CHECK(m.cap[d1 - AUDIO_PLAY_MAX].xruns == 3);
    CHECK(mix_read(&m, d1, got, sizeof(got)) == (size_t)periods_fit * P * sizeof(int16_t));
    free(mix_close(&m, d1)); free(mix_close(&m, d2));
    CHECK(!mix_wants_capture(&m) && mix_mic_owners(&m, owners, 8) == 0);
}

/* Render a tone to its end; returns the frames until the last sample that is not zero (0 = silence) */
static int tone_length(int max_periods, int *peak)
{
    int last = 0;
    *peak = 0;
    for (int p = 0; p < max_periods; p++) {
        mix_render(&m, out, P);
        for (int i = 0; i < P; i++) {
            CHECK(out[2 * i] == out[2 * i + 1]);
            if (out[2 * i]) last = p * P + i + 1;
            if (abs(out[2 * i]) > *peak) *peak = abs(out[2 * i]);
        }
    }
    return last;
}

static void test_tones(void)
{
    fresh();
    int n, peak;
    CHECK(tone_alert(AUDIO_ALERT_COUNT, &n) == NULL && n == 0);
    CHECK(!mix_wants_play(&m));
    /* every alert plays for the sum of its notes and then frees its voice */
    for (int id = 0; id < AUDIO_ALERT_COUNT; id++) {
        const struct tone_step *st = tone_alert(id, &n);
        CHECK(st && n > 0);
        int ms = 0, sound_ms = 0;
        for (int i = 0; i < n; i++) { ms += st[i].ms; if (st[i].hz) sound_ms = ms; }
        mix_set_alert(&m, 100);
        int h = mix_tone_start(&m, st, n, false, 0, 0);
        CHECK(h > 0 && mix_wants_play(&m));
        int len = tone_length(ms / 10 + 2, &peak);
        CHECK(len > (sound_ms - 2) * 48 && len <= sound_ms * 48);
        CHECK(peak > MIX_TONE_AMP - 200 && peak <= MIX_TONE_AMP);
        CHECK(!mix_wants_play(&m));
        mix_tone_stop(&m, h);                                   /* already over: nothing happens */
    }
    /* the alert volume scales it; a note starts and ends softly */
    mix_set_alert(&m, 50);
    int h = mix_tone_start(&m, NULL, 0, false, 1000, 100);
    CHECK(h > 0);
    mix_render(&m, out, P);
    CHECK(abs(out[2]) < 200);                                   /* the fade in */
    CHECK(abs(out[2 * 444]) > 4000 && abs(out[2 * 444]) <= 4096);   /* a peak of the 1 kHz wave, at a quarter */
    int len = tone_length(12, &peak);                           /* 100 ms are ten periods; one is done */
    CHECK(len > 9 * P - 60 && len <= 9 * P && peak <= MIX_TONE_AMP / 4 && peak > 4000);
    /* a looping alert goes on until it is stopped; an old handle does not stop a newer tone */
    const struct tone_step *st = tone_alert(AUDIO_ALERT_ALARM, &n);
    int a = mix_tone_start(&m, st, n, true, 0, 0);
    CHECK(tone_length(300, &peak) > 280 * P);
    mix_tone_stop(&m, a);
    CHECK(!mix_wants_play(&m));
    int b = mix_tone_start(&m, st, n, true, 0, 0);
    CHECK(b > 0 && b != a);
    mix_tone_stop(&m, a);
    CHECK(mix_wants_play(&m));
    mix_tone_stop(&m, b);
    CHECK(!mix_wants_play(&m));
    /* one sound per second: a burst is one sound, and the clock may wrap around */
    uint32_t last = 0;
    bool any = false;
    CHECK(tone_rate_ok(&last, &any, 0, 1000));                  /* the first one, also at time 0 */
    CHECK(!tone_rate_ok(&last, &any, 1, 1000) && !tone_rate_ok(&last, &any, 999, 1000));
    CHECK(tone_rate_ok(&last, &any, 1000, 1000) && !tone_rate_ok(&last, &any, 1999, 1000));
    last = 0xFFFFFF00u;                                         /* 256 ms before the clock wraps */
    CHECK(!tone_rate_ok(&last, &any, 0xFFFFFFFFu, 1000) && !tone_rate_ok(&last, &any, 500, 1000));
    CHECK(tone_rate_ok(&last, &any, 744, 1000) && last == 744);
    int played = 0;
    any = false;
    for (uint32_t t = 5000; t < 15000; t += 7) if (tone_rate_ok(&last, &any, t, 1000)) played++;   /* ten seconds of bursts */
    CHECK(played == 10);
    /* limits and bad arguments */
    for (int i = 0; i < MIX_VOICES; i++) CHECK(mix_tone_start(&m, NULL, 0, false, 440, 50) > 0);
    CHECK(mix_tone_start(&m, NULL, 0, false, 440, 50) == AUDIO_E_BUSY);
    mix_init(&m);
    CHECK(mix_tone_start(&m, NULL, 0, false, 19, 50) == AUDIO_E_INVAL);
    CHECK(mix_tone_start(&m, NULL, 0, false, 440, 0) == AUDIO_E_INVAL);
    CHECK(mix_tone_start(&m, NULL, 0, false, 440, 10001) == AUDIO_E_INVAL);
    static const struct tone_step zero[] = { { 440, 0 } };
    CHECK(mix_tone_start(&m, zero, 1, true, 0, 0) == AUDIO_E_INVAL);
    mix_tone_stop(&m, 0); mix_tone_stop(&m, -3); mix_tone_stop(&m, 0x7FFFFFFF);
}

/* Eight streams of mixed formats for ten seconds: no clipping surprises, no underrun, and a rough figure
 * for the processor time of the mixer on this machine */
static void test_watch(void)
{
    struct snd_watch w = { 0 };
    /* a working device: a period back every 10 ms keeps it so, also across the wrap of the clock */
    uint32_t t = 0xFFFFFF00u;
    watch_begin(&w, t);
    for (int i = 0; i < 200; i++) { t += 10; watch_round(&w, t, 1); }
    CHECK(!w.stalled && !watch_retry(&w, t + 100000));
    /* nothing back: stalled after half a second, not before */
    watch_round(&w, t + WATCH_STALL_MS - 1, 0);
    CHECK(!w.stalled);
    t += WATCH_STALL_MS;
    watch_round(&w, t, 0);
    CHECK(w.stalled);
    /* the null output follows the clock: 48 kHz, nothing lost between rounds that are not whole periods */
    CHECK(watch_due(&w, t) == 0);
    unsigned made = 0;
    for (uint32_t ms = 7; ms <= 7000; ms += 7) made += watch_due(&w, t + ms);
    CHECK(made == 700);
    CHECK(watch_due(&w, t + 7000 + 5000) == WATCH_BURST);       /* a long pause: no flood, and it is over */
    CHECK(watch_due(&w, t + 7000 + 5010) == 1);
    /* restarts: after 5 s, then twice as long each time, at most a minute apart */
    uint32_t at = t, gap = 0, n = 0;
    watch_begin(&w, at);
    for (uint32_t ms = 0; ms <= 400000 && n < 7; ms += 100) {
        if (!watch_retry(&w, at + ms)) continue;
        uint32_t expect = n == 0 ? 5000 : n == 1 ? 10000 : n == 2 ? 20000 : n == 3 ? 40000 : 60000;
        CHECK(ms - gap == expect);
        gap = ms;
        n++;
    }
    CHECK(n == 7 && w.stalled);
    /* a few periods back are not enough, and they do not add up across a silence */
    watch_begin(&w, t);
    watch_round(&w, t + 10, WATCH_BACK_PERIODS - 1);
    CHECK(w.stalled);
    watch_round(&w, t + 10 + WATCH_STALL_MS, WATCH_BACK_PERIODS - 1);
    CHECK(w.stalled);
    watch_round(&w, t + 20 + WATCH_STALL_MS, 1);
    CHECK(!w.stalled);
    /* a device that refused to start is stalled at once */
    watch_fail(&w, t);
    CHECK(w.stalled && watch_due(&w, t + 30) == 3);
}

static void test_load(void)
{
    fresh();
    static const uint32_t rates[8] = { 48000, 44100, 8000, 22050, 48000, 16000, 44100, 32000 };
    for (int i = 0; i < 8; i++) { CHECK(open_play(rates[i], 1 + i % 2) == i); mix_set_gain(&m, i, 30); }
    static int16_t chunk[2048];
    for (unsigned i = 0; i < 2048; i++) chunk[i] = (int16_t)(8000 * sin(2 * PI * i / 64.0));
    clock_t t0 = clock();
    for (int p = 0; p < 1000; p++) {
        for (int i = 0; i < 8; i++)
            while (m.play[i].ring.cap - m.play[i].ring.count >= 2048) mix_write(&m, i, chunk, sizeof(chunk));
        mix_render(&m, out, P);
    }
    double ms = (double)(clock() - t0) * 1000 / CLOCKS_PER_SEC;
    printf("  load: 8 streams for 10 s of sound took %.1f ms of this machine's processor (%.3f%% of one core; tools/audio-test.sh builds with sanitizers, which is slower)\n", ms, ms / 100);
    for (int i = 0; i < 8; i++) CHECK(m.play[i].xruns == 0 && m.play[i].frames > rates[i] * 9);
    CHECK(m.periods == 1000 && m.clipped == 0);
}

int main(void)
{
    mix_init(&m);
    test_sine();
    test_mix_and_saturation();
    test_gain();
    test_resampler();
    test_underrun();
    test_pause_flush_position();
    test_limits();
    test_revoke();
    test_capture();
    test_tones();
    test_watch();
    test_load();
    fresh();
    printf("audio: %d checks, %d failed (struct mixer is %u bytes)\n", checks, failed, (unsigned)sizeof(m));
    return failed ? 1 : 0;
}
