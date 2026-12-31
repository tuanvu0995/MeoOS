/* The mixer core: streams with their ring buffers, the resampler, gains, the mix of one period, capture
 * distribution and the tone generator. Private to audio/ (and to tests/host/test_audio.c).
 *
 * This part has no kernel dependency: no tasks, no locks, no allocation, no floating point. The caller
 * (audio/audio.c) gives every stream its buffer and holds one lock around every call. That is what lets
 * the same code run in the host tests (tools/audio-test.sh).
 *
 * Fixed-point conventions: gains are Q15 (32768 = 1.0, never above); a phase is a uint32_t where 2^32 is
 * one full turn. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "audio.h"

#define MIX_UNITY       32768       /* Q15 1.0 */
#define MIX_VOICES      4           /* alert tones playing at the same time */
#define MIX_TONE_AMP    16384       /* peak of a generated tone: half of full scale (-6 dB) */
#define MIX_TEST_HZ     440         /* the kernel test source */
#define MIX_FADE_STEP   137         /* change of a stream's fade per output frame: MIX_UNITY in 5 ms */
#define MIX_TAPS        16          /* stream frames that make one output frame (RS_TAPS of resample_tab.h) */
#define MIX_SRC_NONE    AUDIO_SRC_COUNT     /* source of a revoked capture stream: nothing feeds it */
#define MIX_DELAY       (MIX_TAPS / 2)  /* frames of the stream's own rate that the resampler delays a stream by */

/* Ring buffer of samples (not bytes). cap is a whole number of frames. */
struct mix_ring { int16_t *buf; uint32_t cap, rd, count; };

struct mix_stream {
    bool     used, capture, draining;
    bool     paused;                /* playback: fades out and then holds its buffer until resumed */
    bool     flushing;              /* playback: fading out; then the first flush_drop samples of the ring go */
    uint8_t  channels;              /* 1 or 2 */
    uint8_t  source;                /* capture: enum audio_source */
    uint8_t  dry;                   /* playback: silent frames fed to the resampler since the ring ran empty,
                                       counted up to MIX_DRY_DONE (then the stream adds nothing to the mix) */
    uint32_t rate;
    uint32_t frac;                  /* resampler position between two source frames, in 1/AUDIO_RATE */
    int32_t  gain;                  /* Q15 */
    int32_t  fade;                  /* Q15, 0..MIX_UNITY: moves towards 0 while paused or flushing, else up */
    uint32_t flush_drop;            /* samples at the head of the ring that a flush still has to drop */
    uint16_t hold;                  /* output frames after a flush before the fade-in starts: the resampler's delay */
    int      owner;                 /* opaque to the core: the task that opened the stream */
    struct mix_ring ring;
    int16_t  hist[2 * MIX_TAPS][2]; /* the newest MIX_TAPS source frames, each stored twice (resample.c) */
    uint8_t  hpos;                  /* where the next frame goes: 0..MIX_TAPS-1 */
    uint32_t xruns;                 /* playback: times the ring ran empty while playing (underrun);
                                       capture: periods dropped because the ring was full (overrun) */
    uint64_t frames;                /* source frames played, or frames captured */
};
#define MIX_DRY_DONE    MIX_TAPS

/* One note of a tone: hz 0 is a pause */
struct tone_step { uint16_t hz, ms; };

struct tone_voice {
    bool     used, loop;
    uint8_t  nsteps, step, gen;     /* gen: changes every time the voice is reused, part of the handle */
    const struct tone_step *steps;  /* NULL: the single note in 'one' (a beep) */
    struct tone_step one;
    uint32_t pos;                   /* frames into the current step */
    uint32_t phase;
};

struct mixer {
    struct mix_stream play[AUDIO_PLAY_MAX], cap[AUDIO_CAP_MAX];
    struct tone_voice voice[MIX_VOICES];
    int32_t  out_gain[2];           /* master volume, mute and balance folded into one gain per channel */
    int32_t  in_gain, alert_gain;
    uint32_t test_phase;
    uint32_t periods;               /* calls of mix_render() */
    uint32_t clipped;               /* output samples that had to be limited */
    int32_t  acc[AUDIO_PERIOD_SAMPLES];
    int16_t  scratch[AUDIO_PERIOD_SAMPLES];
};

/* ---- mixer.c ---- */
void     mix_init(struct mixer *m);
/* Open a stream on the caller's buffer of 'bytes' bytes (AUDIO_RING_MIN..AUDIO_RING_MAX, aligned for
 * int16_t). Returns the handle (playback 0..AUDIO_PLAY_MAX-1, capture from AUDIO_PLAY_MAX) or AUDIO_E_*. */
int      mix_open(struct mixer *m, bool capture, const struct audio_format *fmt, int source,
                  void *buf, size_t bytes, int owner);
/* Close a stream at once. Returns its buffer for the caller to free, NULL for a bad handle. */
void    *mix_close(struct mixer *m, int handle);
struct mix_stream *mix_stream(struct mixer *m, int handle);     /* NULL if the handle is not open */
/* Copy whole frames into a playback stream / out of a capture stream. Returns the bytes copied (0 when the
 * ring is full / empty or the handle is of the wrong kind). */
size_t   mix_write(struct mixer *m, int handle, const void *data, size_t bytes);
size_t   mix_read(struct mixer *m, int handle, void *data, size_t bytes);
/* No more data will come: running empty is then not an underrun. */
void     mix_drain(struct mixer *m, int handle);
/* A playback stream has nothing left to play (also true before the first write). */
bool     mix_idle(struct mixer *m, int handle);
/* Pause: the stream fades out over 5 ms and then adds nothing, keeps what is in its ring and counts no
 * underrun. Resume: it fades in and plays on from where it stopped; nothing is lost. */
int      mix_pause(struct mixer *m, int handle, bool on);
/* Throw away what was written and not yet played (a seek, a stop): the sound fades out over 5 ms, then the
 * old data is dropped. What is written after this call is kept and fades in after the old sound has gone. */
int      mix_flush(struct mixer *m, int handle);
/* Where a playback stream is: *played = frames taken from its ring since it was opened; *queued = frames
 * written and not yet taken. A frame is heard MIX_DELAY frames, plus what the device has queued, after it
 * was taken. For a capture stream: *played = frames captured, *queued = frames waiting to be read.
 * Returns 0 or AUDIO_E_INVAL. */
int      mix_position(struct mixer *m, int handle, uint64_t *played, uint32_t *queued);
/* A capture stream may no longer record (its permission was withdrawn): it gets no more frames, what it has
 * buffered is thrown away, and it no longer counts as recording. The handle stays open (so nobody else gets
 * the slot) until it is closed. Returns 0 or AUDIO_E_INVAL. */
int      mix_revoke(struct mixer *m, int handle);
int      mix_set_gain(struct mixer *m, int handle, int percent);
int32_t  mix_volume_q15(int percent);       /* 0..100 to a gain, square law: 50 is a quarter (-12 dB) */
void     mix_set_output(struct mixer *m, int volume, bool mute, int balance);
void     mix_set_input(struct mixer *m, int volume);
void     mix_set_alert(struct mixer *m, int volume);
/* Start a tone: steps[n] (must stay valid), or one note when steps is NULL. Returns a handle > 0 or AUDIO_E_BUSY. */
int      mix_tone_start(struct mixer *m, const struct tone_step *steps, int n, bool loop, unsigned hz, unsigned ms);
void     mix_tone_stop(struct mixer *m, int handle);
/* Mix the next 'frames' (<= AUDIO_PERIOD_FRAMES) frames of every playback stream and tone into out[] (stereo),
 * and feed the monitor and test capture streams. */
void     mix_render(struct mixer *m, int16_t *out, unsigned frames);
/* Give 'frames' stereo frames from 'source' to the capture streams that listen to it. */
void     mix_capture(struct mixer *m, int source, const int16_t *stereo, unsigned frames);
/* Does anything need the device: an open stream or a playing tone / a capture stream from the device? */
bool     mix_wants_play(const struct mixer *m);
bool     mix_wants_capture(const struct mixer *m);
/* Owners of the open capture streams from the device (the microphone indicator). Returns how many. */
int      mix_mic_owners(const struct mixer *m, int *owners, int max);

/* ---- resample.c ---- */
/* Add the next 'frames' output frames of a playback stream, converted to AUDIO_RATE stereo and scaled by
 * 'gain' (Q15), to acc[] (stereo, 32-bit). */
void     mix_resample(struct mix_stream *s, int32_t *acc, unsigned frames, int32_t gain);

/* ---- tone.c ---- */
int32_t  tone_sin(uint32_t phase);          /* sine in Q15: -32767..32767 */
/* Continuous sine at AUDIO_RATE into mono[]; *phase carries on from call to call. */
void     tone_sine(uint32_t *phase, unsigned hz, int amp, int16_t *mono, unsigned frames);
/* Next frames of a voice into mono[] (the rest is zero). Returns false when the tone has ended. */
bool     tone_render(struct tone_voice *v, int16_t *mono, unsigned frames);
/* ---- a device that stops taking samples (watch.c) ---- */
#define WATCH_STALL_MS      500     /* nothing given back for this long while playing: the device is stalled */
#define WATCH_BACK_PERIODS  20      /* periods it has to give back before it counts as working again */
#define WATCH_RETRY_MS      5000    /* a stalled device is restarted after this, then twice as long, ... */
#define WATCH_RETRY_MAX_MS  60000   /* ... up to this: a restart may hold up the whole machine for a while */
#define WATCH_BURST         50      /* most periods of null output made up in one go */

struct snd_watch {
    bool     stalled;               /* kept while nothing plays: the next sound starts on the null output */
    uint32_t last_ms;               /* when the device last gave a period back, or playing began */
    uint32_t base_ms;               /* null output: up to where the clock has been turned into periods */
    uint32_t back;                  /* periods given back while stalled */
    uint32_t retry_ms, retry_gap;   /* when to restart the device next, and how long after that */
};
void     watch_begin(struct snd_watch *w, uint32_t now_ms);         /* playing begins */
void     watch_fail(struct snd_watch *w, uint32_t now_ms);          /* the device did not even start */
/* One round of the audio task while playing: 'given_back' periods have returned from the device. */
void     watch_round(struct snd_watch *w, uint32_t now_ms, unsigned given_back);
unsigned watch_due(struct snd_watch *w, uint32_t now_ms);           /* stalled: periods to make by the clock */
bool     watch_retry(struct snd_watch *w, uint32_t now_ms);         /* stalled: restart the device now? */

/* At most one sound per 'gap_ms': true if a sound may start at now_ms (and it is then remembered in
 * *last_ms and *any). The clock may wrap around. */
bool     tone_rate_ok(uint32_t *last_ms, bool *any, uint32_t now_ms, uint32_t gap_ms);
/* The notes of an alert; *n receives how many. NULL for an unknown id. */
const struct tone_step *tone_alert(int id, int *n);

static inline int16_t mix_sat16(int32_t v)
{
    return (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
}
