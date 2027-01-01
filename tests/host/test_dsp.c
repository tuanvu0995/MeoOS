/* Host-side tests for audio/dsp_core.c: the OSS request numbers, frames that arrive in pieces, the buffer
 * size a stream is granted, volume packing. Run with tools/audio-test.sh. */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "../../sdk/audio/dsp_core.h"

static int failed, checks;
#define CHECK(c) do { checks++; if (!(c)) { failed++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

/* A sink with limited room that records what it was given */
static uint8_t got[4096];
static size_t got_n, room, calls;
static size_t sink(void *ctx, const void *frames, size_t n)
{
    unsigned frame = *(unsigned *)ctx;
    calls++;
    CHECK(n % frame == 0 && n > 0);
    size_t take = n < room ? n : room / frame * frame;
    memcpy(got + got_n, frames, take);
    got_n += take; room -= take;
    return take;
}

static void test_numbers(void)
{
    /* the values every OSS program is compiled with */
    CHECK(SNDCTL_DSP_RESET == 0x5000 && SNDCTL_DSP_SYNC == 0x5001 && SNDCTL_DSP_POST == 0x5008);
    CHECK(SNDCTL_DSP_SPEED == 0xC0045002u && SNDCTL_DSP_STEREO == 0xC0045003u && SNDCTL_DSP_GETBLKSIZE == 0xC0045004u);
    CHECK(SNDCTL_DSP_SETFMT == 0xC0045005u && SNDCTL_DSP_CHANNELS == 0xC0045006u && SNDCTL_DSP_SETFRAGMENT == 0xC004500Au);
    CHECK(SNDCTL_DSP_GETFMTS == 0x8004500Bu && SNDCTL_DSP_GETOSPACE == 0x8010500Cu && SNDCTL_DSP_GETCAPS == 0x8004500Fu);
    CHECK(SNDCTL_DSP_GETISPACE == 0x8010500Du);
    CHECK(SNDCTL_DSP_GETTRIGGER == 0x80045010u && SNDCTL_DSP_SETTRIGGER == 0x40045010u);
    CHECK(SNDCTL_DSP_GETOPTR == 0x800C5012u && SNDCTL_DSP_GETODELAY == 0x80045017u);
    CHECK(SNDCTL_DSP_GETPLAYVOL == 0x80045018u && SNDCTL_DSP_SETPLAYVOL == 0xC0045018u);
    CHECK(SOUND_MIXER_READ_VOLUME == 0x80044D00u && SOUND_MIXER_WRITE_VOLUME == 0xC0044D00u);
    CHECK(SOUND_MIXER_READ_MIC == 0x80044D07u && SOUND_MIXER_WRITE_MIC == 0xC0044D07u && SOUND_MIXER_READ_DEVMASK == 0x80044DFEu);
    CHECK(sizeof(struct oss_buf_info) == 16 && sizeof(struct oss_count_info) == 12 && sizeof(struct c3_dsp_pos) == 24);
    CHECK(C3_DSP_GETPOS == 0x80185080u && C3_MIXER_READ_MUTE == 0x80044D80u && C3_MIXER_WRITE_MUTE == 0xC0044D80u);
}

static void test_join(void)
{
    /* every way of cutting a stream of frames into writes gives the same frames */
    uint8_t src[600];
    for (unsigned i = 0; i < sizeof(src); i++) src[i] = (uint8_t)(i * 7 + 1);
    for (unsigned frame = 2; frame <= 4; frame += 2) {
        for (unsigned cut = 1; cut <= 9; cut++) {
            struct dsp_join j = { { 0 }, 0 };
            got_n = 0; room = sizeof(got);
            for (size_t at = 0; at < sizeof(src); ) {
                size_t n = (at / cut % 3 == 0 ? cut : cut + 3);
                if (n > sizeof(src) - at) n = sizeof(src) - at;
                CHECK(dsp_join_write(&j, frame, src + at, n, sink, &frame) == n);
                at += n;
            }
            CHECK(got_n == sizeof(src) / frame * frame && !memcmp(got, src, got_n) && j.have == sizeof(src) % frame);
        }
    }
    /* a full sink: nothing is lost and nothing is taken twice */
    unsigned frame = 4;
    struct dsp_join j = { { 0 }, 0 };
    got_n = 0; room = 8;
    CHECK(dsp_join_write(&j, frame, src, 3, sink, &frame) == 3 && got_n == 0);          /* part of a frame: kept */
    CHECK(dsp_join_write(&j, frame, src + 3, 30, sink, &frame) == 1 + 4);               /* joined frame, then one more fits */
    CHECK(got_n == 8 && j.have == 0);
    size_t at = 8;
    CHECK(dsp_join_write(&j, frame, src + at, 25, sink, &frame) == 0);                  /* no room at all */
    room = 100;
    CHECK(dsp_join_write(&j, frame, src + at, 25, sink, &frame) == 25 && j.have == 1);
    at += 25;
    room = 0;                                                   /* the frame is completed while the sink is full */
    CHECK(dsp_join_write(&j, frame, src + at, 10, sink, &frame) == 3 && j.have == 4);
    at += 3;
    CHECK(dsp_join_write(&j, frame, src + at, 10, sink, &frame) == 0 && j.have == 4);   /* it waits, nothing more is taken */
    room = 100;
    CHECK(dsp_join_write(&j, frame, src + at, 7, sink, &frame) == 7 && j.have == 3);
    at += 7;
    CHECK(got_n == 40 && !memcmp(got, src, got_n) && at == 43);
    calls = 0;
    CHECK(dsp_join_write(&j, frame, src, 0, sink, &frame) == 0 && calls == 0);
}

/* A source of numbered bytes that hands out whole frames, at most 'avail' bytes */
static size_t next_byte, avail;
static size_t source(void *ctx, void *frames, size_t n)
{
    unsigned frame = *(unsigned *)ctx;
    CHECK(n % frame == 0 && n > 0);
    size_t take = n < avail ? n : avail / frame * frame;
    for (size_t i = 0; i < take; i++) ((uint8_t *)frames)[i] = (uint8_t)(next_byte++ * 7 + 1);
    avail -= take;
    return take;
}

static void test_split(void)
{
    /* every way of cutting the reads gives the same bytes in the same order, none lost, none twice */
    for (unsigned frame = 2; frame <= 4; frame += 2) {
        for (unsigned cut = 1; cut <= 9; cut++) {
            struct dsp_join j = { { 0 }, 0 };
            uint8_t out[640];
            size_t at = 0;
            next_byte = 0; avail = 100000;
            for (int k = 0; at < 600; k++) {
                size_t n = k % 3 == 0 ? cut : cut + 3;
                size_t r = dsp_split_read(&j, frame, out + at, n, source, &frame);
                CHECK(r > 0 && r <= n);
                at += r;
            }
            bool same = true;
            for (size_t i = 0; i < at; i++) if (out[i] != (uint8_t)(i * 7 + 1)) same = false;
            CHECK(same && next_byte - at == j.have);            /* what was fetched and not handed out waits */
        }
    }
    /* a source that runs dry */
    unsigned frame = 4;
    struct dsp_join j = { { 0 }, 0 };
    uint8_t out[64];
    next_byte = 0; avail = 8;
    CHECK(dsp_split_read(&j, frame, out, 30, source, &frame) == 8);         /* two frames were there */
    CHECK(dsp_split_read(&j, frame, out, 30, source, &frame) == 0);
    CHECK(dsp_split_read(&j, frame, out, 3, source, &frame) == 0 && j.have == 0);   /* not even one frame: nothing is kept */
    avail = 4;
    CHECK(dsp_split_read(&j, frame, out, 3, source, &frame) == 3 && j.have == 1 && out[0] == (uint8_t)(8 * 7 + 1));
    avail = 0;
    CHECK(dsp_split_read(&j, frame, out, 10, source, &frame) == 1 && out[0] == (uint8_t)(11 * 7 + 1));    /* the byte that waited */
    CHECK(dsp_split_read(&j, frame, out, 0, source, &frame) == 0);
}

/* A grant table of the test: (app id, user) pairs that may record; every question is written down */
static const char *granted[4][2];
static char asked[256];
static bool allowed(const char *app_id, int uid)
{
    char line[48];
    snprintf(line, sizeof(line), "%s/%d ", app_id, uid);
    strcat(asked, line);
    for (int i = 0; i < 4; i++)
        if (granted[i][0] && !strcmp(granted[i][0], app_id) && atoi(granted[i][1]) == uid) return true;
    return false;
}

static void test_recheck(void)
{
    /* the same app recording as two users, another app, a system app, and a slot that is not recording */
    struct dsp_recorder r[5] = {
        { "recorder", 1000, true, true, false },
        { "recorder", 1001, true, true, false },
        { "chat", 1000, true, true, false },
        { "prefs", 0, false, true, false },
        { "old", 1000, true, false, false },
    };
    granted[0][0] = "recorder"; granted[0][1] = "1000";
    granted[1][0] = "recorder"; granted[1][1] = "1001";
    granted[2][0] = "chat"; granted[2][1] = "1000";
    asked[0] = 0;
    CHECK(dsp_recheck(r, 5, allowed) == 0);
    /* asked with the saved app id and user of each recorder; the system app and the idle slot are not asked about */
    CHECK(!strcmp(asked, "recorder/1000 recorder/1001 chat/1000 "));

    /* user 1001 switches the recorder off: only her stream goes, user 1000's goes on */
    granted[1][0] = NULL;
    CHECK(dsp_recheck(r, 5, allowed) == 1u << 1);
    CHECK(r[1].revoked && !r[1].active && !r[0].revoked && r[0].active && !r[2].revoked);
    asked[0] = 0;
    CHECK(dsp_recheck(r, 5, allowed) == 0 && !strcmp(asked, "recorder/1000 chat/1000 "));     /* a revoked one is not asked about again */
    /* a grant for another user of the same app does not help: chat is granted to 1001, records as 1000 */
    granted[2][1] = "1001";
    CHECK(dsp_recheck(r, 5, allowed) == 1u << 2 && r[2].revoked);
    /* everything gone: the system app still records */
    granted[0][0] = NULL;
    CHECK(dsp_recheck(r, 5, allowed) == 1u << 0);
    CHECK(r[3].active && !r[3].revoked && dsp_recheck(r, 5, allowed) == 0 && dsp_recheck(r, 0, allowed) == 0);
}

static void test_sizes(void)
{
    CHECK(dsp_fragment_bytes(0x0004000C) == 4 * 4096);          /* 4 fragments of 4096 bytes */
    CHECK(dsp_fragment_bytes(0x0010000A) == 16 * 1024);
    CHECK(dsp_fragment_bytes(0x7FFF000C) == AUDIO_RING_MAX);    /* "no limit" */
    CHECK(dsp_fragment_bytes(0x00020011) == AUDIO_RING_MAX);    /* 2 x 128 KB is more than the limit */
    CHECK(dsp_fragment_bytes(0x0000000C) == 0 && dsp_fragment_bytes(0x00040003) == 0 && dsp_fragment_bytes(0x00040012) == 0);

    CHECK(dsp_ring_grant(0, 0) == AUDIO_RING_MIN && dsp_ring_grant(100, 0) == AUDIO_RING_MIN);
    CHECK(dsp_ring_grant(40000, 0) == 36864);                   /* whole 4 KB */
    CHECK(dsp_ring_grant(AUDIO_RING_MAX, 0) == AUDIO_RING_MAX && dsp_ring_grant(1u << 30, 0) == AUDIO_RING_MAX);
    CHECK(dsp_ring_grant(AUDIO_RING_MAX, AUDIO_RING_TOTAL - 40000) == 36864);   /* what is left of the total */
    CHECK(dsp_ring_grant(0, AUDIO_RING_TOTAL - AUDIO_RING_MIN) == AUDIO_RING_MIN);
    CHECK(dsp_ring_grant(0, AUDIO_RING_TOTAL - AUDIO_RING_MIN + 1) == 0);       /* not even the smallest */
    CHECK(dsp_ring_grant(AUDIO_RING_MAX, AUDIO_RING_TOTAL) == 0 && dsp_ring_grant(0, AUDIO_RING_TOTAL + 5) == 0);
    /* the default ring for all sixteen playback streams fits in the total */
    CHECK((size_t)AUDIO_PLAY_MAX * AUDIO_RING_MIN <= AUDIO_RING_TOTAL);

    CHECK(dsp_vol_pack(60, 60) == 0x3C3C && dsp_vol_unpack(0x3C3C) == 60);
    CHECK(dsp_vol_unpack(0x1450) == 80 && dsp_vol_unpack(0x5014) == 80 && dsp_vol_unpack(0xFFFF) == 100 && dsp_vol_unpack(0) == 0);
}

int main(void)
{
    test_numbers();
    test_join();
    test_split();
    test_recheck();
    test_sizes();
    printf("dsp: %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
