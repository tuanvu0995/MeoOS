/* user/lib/gfx_simd.c against the per-pixel sums of gui/gfx.c (mix() and put()), on every length 0..40 and random
 * pixels, and how long each takes. Run by tools/gfx-test.sh; on x86-64 hosts the AVX2 and SSE2 paths both. */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include "gfx_simd.h"

static uint32_t mix(uint32_t d, uint32_t c, unsigned a)
{
    if (a >= 255) return c & 0xFFFFFF;
    if (!a) return d;
    uint32_t out = 0;
    for (int k = 0; k < 24; k += 8) {
        unsigned v = ((d >> k) & 0xFF) * (255 - a) + ((c >> k) & 0xFF) * a;
        out |= ((v + 127) / 255) << k;
    }
    return out;
}

static uint32_t seed = 12345;
static uint32_t rnd(void) { seed = seed * 1103515245u + 12345u; return seed ^ (seed >> 15); }

static int failed;
static void check(const char *what, int n, const uint32_t *got, const uint32_t *want)
{
    for (int i = 0; i < n; i++)
        if (got[i] != want[i]) {
            if (failed++ < 10) printf("FAIL %s n %d px %d: %08x, want %08x\n", what, n, i, got[i], want[i]);
            return;
        }
}

/* the vector part, then the rest as gfx.c does it */
static void blend(uint32_t *p, int n, uint32_t c) { for (int i = gfx_simd_blend(p, n, c); i < n; i++) p[i] = mix(p[i], c, c >> 24); }
static void image(uint32_t *d, const uint32_t *s, int n) { for (int i = gfx_simd_image(d, s, n); i < n; i++) d[i] = mix(d[i], s[i], s[i] >> 24); }
static void cover(uint32_t *p, const uint8_t *k, int n, uint32_t c)
{
    for (int i = gfx_simd_cover(p, k, n, c); i < n; i++) p[i] = mix(p[i], c, ((c >> 24) * k[i] + 127) / 255);
}

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }

enum { W = 1024 };
static uint32_t d[W], want[W], src[W], scratch[W];
static uint8_t cov[W];

static void bench(void)
{
    uint32_t c = 0x80336699u;
    for (int i = 0; i < W; i++) { d[i] = rnd(); src[i] = rnd(); cov[i] = (uint8_t)rnd(); }
    const int rounds = 20000;
    double t0 = now();
    for (int r = 0; r < rounds; r++) for (int i = 0; i < W; i++) d[i] = mix(d[i], c, c >> 24);
    double t1 = now();
    for (int r = 0; r < rounds; r++) blend(d, W, c);
    double t2 = now();
    for (int r = 0; r < rounds; r++) for (int i = 0; i < W; i++) d[i] = mix(d[i], src[i], src[i] >> 24);
    double t3 = now();
    for (int r = 0; r < rounds; r++) image(d, src, W);
    double t4 = now();
    for (int r = 0; r < rounds; r++) for (int i = 0; i < W; i++) d[i] = mix(d[i], c, ((c >> 24) * cov[i] + 127) / 255);
    double t5 = now();
    for (int r = 0; r < rounds; r++) cover(d, cov, W, c);
    double t6 = now();
    double px = (double)rounds * W / 1e6;
    printf("Mpx/s  per pixel / vector:  blend %.0f / %.0f   image %.0f / %.0f   cover %.0f / %.0f\n",
           px / (t1 - t0), px / (t2 - t1), px / (t3 - t2), px / (t4 - t3), px / (t5 - t4), px / (t6 - t5));
}

int main(void)
{
    for (int round = 0; round < 400; round++)
        for (int n = 0; n <= 40; n++) {
            uint32_t c = rnd();
            if (round == 0) c = (c & 0xFFFFFF) | 0xFF000000u;   /* opaque */
            if (round == 1) c &= 0xFFFFFF;                      /* clear */
            for (int i = 0; i < n; i++) {
                d[i] = rnd(); src[i] = rnd(); cov[i] = (uint8_t)rnd();
                if (rnd() % 4 == 0) src[i] = rnd() % 2 ? src[i] | 0xFF000000u : src[i] & 0xFFFFFF;
                if (rnd() % 4 == 0) cov[i] = rnd() % 2 ? 255 : 0;
            }
            unsigned a = c >> 24;
            memcpy(scratch, d, sizeof(d));
            for (int i = 0; i < n; i++) want[i] = mix(d[i], c, a);
            if (a && a < 255) { blend(scratch, n, c); check("blend", n, scratch, want); }
            memcpy(scratch, d, sizeof(d));
            for (int i = 0; i < n; i++) want[i] = mix(d[i], src[i], src[i] >> 24);
            image(scratch, src, n); check("image", n, scratch, want);
            memcpy(scratch, d, sizeof(d));
            for (int i = 0; i < n; i++) want[i] = mix(d[i], c, (a * cov[i] + 127) / 255);
            cover(scratch, cov, n, c); check("cover", n, scratch, want);
        }
    printf("gfx_simd: %s\n", failed ? "FAILED" : "all pixels as mix()");
    bench();
    return failed != 0;
}
