/* The mixer core: the stream table, ring buffers, gains, the mix of one period and capture distribution.
 * See mixer.h for the rules (no kernel dependency, the caller locks and owns the memory) and
 * docs/system/audio-design.md for the algorithm. */
#include "mixer.h"
#include <string.h>

void mix_init(struct mixer *m)
{
    memset(m, 0, sizeof(*m));
    mix_set_output(m, AUDIO_DEFAULT_VOLUME, false, 0);
    mix_set_input(m, 80);
    mix_set_alert(m, 70);
}

struct mix_stream *mix_stream(struct mixer *m, int handle)
{
    struct mix_stream *s;
    if (handle >= 0 && handle < AUDIO_PLAY_MAX) s = &m->play[handle];
    else if (handle >= AUDIO_PLAY_MAX && handle < AUDIO_PLAY_MAX + AUDIO_CAP_MAX) s = &m->cap[handle - AUDIO_PLAY_MAX];
    else return NULL;
    return s->used ? s : NULL;
}

int mix_open(struct mixer *m, bool capture, const struct audio_format *fmt, int source,
             void *buf, size_t bytes, int owner)
{
    if (!fmt || !buf || bytes < AUDIO_RING_MIN || bytes > AUDIO_RING_MAX) return AUDIO_E_INVAL;
    if (fmt->channels != 1 && fmt->channels != 2) return AUDIO_E_INVAL;
    if (fmt->rate < AUDIO_RATE_MIN || fmt->rate > AUDIO_RATE) return AUDIO_E_INVAL;
    if (capture && (fmt->rate != AUDIO_RATE || source < 0 || source >= AUDIO_SRC_COUNT)) return AUDIO_E_INVAL;     /* not MIX_SRC_NONE */

    struct mix_stream *tab = capture ? m->cap : m->play;
    int n = capture ? AUDIO_CAP_MAX : AUDIO_PLAY_MAX, i;
    for (i = 0; i < n && tab[i].used; i++) {}
    if (i == n) return AUDIO_E_BUSY;

    struct mix_stream *s = &tab[i];
    memset(s, 0, sizeof(*s));
    s->used = true;
    s->capture = capture;
    s->channels = fmt->channels;
    s->source = (uint8_t)source;
    s->rate = fmt->rate;
    s->frac = AUDIO_RATE;               /* the first output frame reads the first source frame */
    s->dry = MIX_DRY_DONE;              /* nothing to play yet */
    s->gain = MIX_UNITY;
    s->fade = MIX_UNITY;
    s->owner = owner;
    s->ring.buf = buf;
    s->ring.cap = (uint32_t)(bytes / sizeof(int16_t) / fmt->channels * fmt->channels);
    return capture ? AUDIO_PLAY_MAX + i : i;
}

void *mix_close(struct mixer *m, int handle)
{
    struct mix_stream *s = mix_stream(m, handle);
    if (!s) return NULL;
    s->used = false;
    return s->ring.buf;
}

size_t mix_write(struct mixer *m, int handle, const void *data, size_t bytes)
{
    struct mix_stream *s = mix_stream(m, handle);
    if (!s || s->capture) return 0;
    struct mix_ring *r = &s->ring;
    uint32_t n = (uint32_t)(bytes / sizeof(int16_t) / s->channels * s->channels);     /* samples, whole frames */
    if (n > r->cap - r->count) n = r->cap - r->count;
    uint32_t wr = r->rd + r->count;
    if (wr >= r->cap) wr -= r->cap;
    uint32_t first = n < r->cap - wr ? n : r->cap - wr;
    memcpy(r->buf + wr, data, first * sizeof(int16_t));
    memcpy(r->buf, (const uint8_t *)data + first * sizeof(int16_t), (n - first) * sizeof(int16_t));
    r->count += n;
    return n * sizeof(int16_t);
}

size_t mix_read(struct mixer *m, int handle, void *data, size_t bytes)
{
    struct mix_stream *s = mix_stream(m, handle);
    if (!s || !s->capture) return 0;
    struct mix_ring *r = &s->ring;
    uint32_t n = (uint32_t)(bytes / sizeof(int16_t) / s->channels * s->channels);
    if (n > r->count) n = r->count;
    uint32_t first = n < r->cap - r->rd ? n : r->cap - r->rd;
    memcpy(data, r->buf + r->rd, first * sizeof(int16_t));
    memcpy((uint8_t *)data + first * sizeof(int16_t), r->buf, (n - first) * sizeof(int16_t));
    r->rd = r->rd + n >= r->cap ? r->rd + n - r->cap : r->rd + n;
    r->count -= n;
    return n * sizeof(int16_t);
}

void mix_drain(struct mixer *m, int handle)
{
    struct mix_stream *s = mix_stream(m, handle);
    if (s) s->draining = true;
}

static bool silent(const struct mix_stream *s)
{
    return s->ring.count < s->channels && s->dry >= MIX_DRY_DONE;
}

bool mix_idle(struct mixer *m, int handle)
{
    struct mix_stream *s = mix_stream(m, handle);
    return !s || s->capture || (silent(s) && !s->flushing);
}

int mix_pause(struct mixer *m, int handle, bool on)
{
    struct mix_stream *s = mix_stream(m, handle);
    if (!s || s->capture) return AUDIO_E_INVAL;
    s->paused = on;
    return 0;
}

/* The fade of a flush has reached silence: drop the old data and start the stream afresh */
static void flush_now(struct mix_stream *s)
{
    struct mix_ring *r = &s->ring;
    uint32_t n = s->flush_drop < r->count ? s->flush_drop : r->count;
    r->rd = r->rd + n >= r->cap ? r->rd + n - r->cap : r->rd + n;
    r->count -= n;
    memset(s->hist, 0, sizeof(s->hist));
    s->flush_drop = 0;
    s->flushing = false;
    s->frac = AUDIO_RATE;
    s->dry = MIX_DRY_DONE;
    s->fade = 0;                        /* what comes next fades in, once it has passed the resampler */
    s->hold = (uint16_t)(MIX_DELAY * AUDIO_RATE / s->rate);
}

int mix_flush(struct mixer *m, int handle)
{
    struct mix_stream *s = mix_stream(m, handle);
    if (!s || s->capture) return AUDIO_E_INVAL;
    s->draining = false;
    s->flush_drop = s->ring.count;
    s->flushing = true;
    if (s->fade == 0 || silent(s)) flush_now(s);    /* nothing is sounding: no fade needed */
    return 0;
}

int mix_position(struct mixer *m, int handle, uint64_t *played, uint32_t *queued)
{
    struct mix_stream *s = mix_stream(m, handle);
    if (!s) return AUDIO_E_INVAL;
    if (played) *played = s->frames;
    if (s->capture) {
        if (queued) *queued = s->ring.count / s->channels;
        return 0;
    }
    if (queued) *queued = (s->ring.count - (s->flush_drop < s->ring.count ? s->flush_drop : s->ring.count)) / s->channels;
    return 0;
}

int mix_revoke(struct mixer *m, int handle)
{
    struct mix_stream *s = mix_stream(m, handle);
    if (!s || !s->capture) return AUDIO_E_INVAL;
    s->source = MIX_SRC_NONE;
    s->ring.rd = s->ring.count = 0;
    return 0;
}

/* Add the next frames of one playback stream to the sum, with its fade: full level takes the fast path,
 * a fade is done frame by frame, and a stream that is paused or has nothing to play adds nothing. */
static void render_stream(struct mixer *m, struct mix_stream *s, unsigned frames)
{
    for (unsigned done = 0; done < frames; ) {
        int32_t target = s->paused || s->flushing ? 0 : MIX_UNITY;
        if (s->fade == target) {
            if (s->flushing) { flush_now(s); continue; }
            if (target && !silent(s)) mix_resample(s, m->acc + 2 * done, frames - done, s->gain);
            return;
        }
        if (target && silent(s)) { s->fade = target; return; }     /* nothing to fade in */
        if (target && s->hold) s->hold--;
        else s->fade += target ? MIX_FADE_STEP : -MIX_FADE_STEP;
        if (s->fade < 0) s->fade = 0;
        if (s->fade > MIX_UNITY) s->fade = MIX_UNITY;
        mix_resample(s, m->acc + 2 * done, 1, (int32_t)(((int64_t)s->gain * s->fade) >> 15));
        done++;
    }
}

int32_t mix_volume_q15(int percent)
{
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    return percent * percent * MIX_UNITY / 10000;
}

int mix_set_gain(struct mixer *m, int handle, int percent)
{
    struct mix_stream *s = mix_stream(m, handle);
    if (!s) return AUDIO_E_INVAL;
    s->gain = mix_volume_q15(percent);
    return 0;
}

void mix_set_output(struct mixer *m, int volume, bool mute, int balance)
{
    int32_t g = mute ? 0 : mix_volume_q15(volume);
    if (balance < -50) balance = -50;
    if (balance > 50) balance = 50;
    m->out_gain[0] = balance > 0 ? g * (50 - balance) / 50 : g;
    m->out_gain[1] = balance < 0 ? g * (50 + balance) / 50 : g;
}

void mix_set_input(struct mixer *m, int volume) { m->in_gain = mix_volume_q15(volume); }
void mix_set_alert(struct mixer *m, int volume) { m->alert_gain = mix_volume_q15(volume); }

int mix_tone_start(struct mixer *m, const struct tone_step *steps, int n, bool loop, unsigned hz, unsigned ms)
{
    if (steps ? n < 1 || n > 255 : hz < 20 || hz > 20000 || ms < 1 || ms > 10000) return AUDIO_E_INVAL;
    for (int i = 0; steps && i < n; i++) if (!steps[i].ms) return AUDIO_E_INVAL;
    for (int i = 0; i < MIX_VOICES; i++) {
        struct tone_voice *v = &m->voice[i];
        if (v->used) continue;
        uint8_t gen = (uint8_t)(v->gen + 1);
        memset(v, 0, sizeof(*v));
        v->used = true;
        v->loop = loop;
        v->gen = gen;
        v->steps = steps;
        v->nsteps = (uint8_t)(steps ? n : 1);
        v->one = (struct tone_step){ (uint16_t)hz, (uint16_t)ms };
        return ((int)gen << 8) | (i + 1);
    }
    return AUDIO_E_BUSY;
}

void mix_tone_stop(struct mixer *m, int handle)
{
    int i = (handle & 0xFF) - 1;
    if (handle <= 0 || i < 0 || i >= MIX_VOICES) return;
    if (m->voice[i].gen == (uint8_t)(handle >> 8)) m->voice[i].used = false;
}

void mix_render(struct mixer *m, int16_t *out, unsigned frames)
{
    if (frames > AUDIO_PERIOD_FRAMES) frames = AUDIO_PERIOD_FRAMES;
    memset(m->acc, 0, frames * 2 * sizeof(m->acc[0]));

    for (int i = 0; i < AUDIO_PLAY_MAX; i++)
        if (m->play[i].used) render_stream(m, &m->play[i], frames);

    for (int i = 0; i < MIX_VOICES; i++) {
        struct tone_voice *v = &m->voice[i];
        if (!v->used) continue;
        if (!tone_render(v, m->scratch, frames)) v->used = false;
        for (unsigned k = 0; k < frames; k++) {
            int32_t a = (m->scratch[k] * m->alert_gain) >> 15;
            m->acc[2 * k] += a;
            m->acc[2 * k + 1] += a;
        }
    }

    /* master gain per channel, then limit to 16 bits (a saturating sum: no wrap-around) */
    for (unsigned k = 0; k < frames * 2; k++) {
        int64_t v = ((int64_t)m->acc[k] * m->out_gain[k & 1]) >> 15;
        if (v > 32767) { v = 32767; m->clipped++; }
        else if (v < -32768) { v = -32768; m->clipped++; }
        out[k] = (int16_t)v;
    }
    m->periods++;

    bool monitor = false, test = false;
    for (int i = 0; i < AUDIO_CAP_MAX; i++) {
        if (!m->cap[i].used) continue;
        if (m->cap[i].source == AUDIO_SRC_MONITOR) monitor = true;
        if (m->cap[i].source == AUDIO_SRC_TEST) test = true;
    }
    if (monitor) mix_capture(m, AUDIO_SRC_MONITOR, out, frames);
    if (test) {
        tone_sine(&m->test_phase, MIX_TEST_HZ, MIX_TONE_AMP, m->scratch, frames);
        for (unsigned k = frames; k-- > 0; ) m->scratch[2 * k] = m->scratch[2 * k + 1] = m->scratch[k];
        mix_capture(m, AUDIO_SRC_TEST, m->scratch, frames);
    }
}

void mix_capture(struct mixer *m, int source, const int16_t *stereo, unsigned frames)
{
    int32_t gain = source == AUDIO_SRC_DEVICE ? m->in_gain : MIX_UNITY;
    for (int i = 0; i < AUDIO_CAP_MAX; i++) {
        struct mix_stream *s = &m->cap[i];
        if (!s->used || s->source != source) continue;
        struct mix_ring *r = &s->ring;
        if (r->cap - r->count < frames * s->channels) { s->xruns++; continue; }    /* full: drop the period */
        uint32_t wr = r->rd + r->count;
        if (wr >= r->cap) wr -= r->cap;
        for (unsigned k = 0; k < frames; k++) {
            int32_t l = (stereo[2 * k] * gain) >> 15, rt = (stereo[2 * k + 1] * gain) >> 15;
            if (s->channels == 1) {
                r->buf[wr] = (int16_t)((l + rt) / 2);
            } else {
                r->buf[wr] = (int16_t)l;
                if (++wr == r->cap) wr = 0;
                r->buf[wr] = (int16_t)rt;
            }
            if (++wr == r->cap) wr = 0;
        }
        r->count += frames * s->channels;
        s->frames += frames;
    }
}

bool mix_wants_play(const struct mixer *m)
{
    for (int i = 0; i < AUDIO_PLAY_MAX; i++) if (m->play[i].used) return true;
    for (int i = 0; i < MIX_VOICES; i++) if (m->voice[i].used) return true;
    /* monitor and test streams are clocked by the playback periods */
    for (int i = 0; i < AUDIO_CAP_MAX; i++)
        if (m->cap[i].used && (m->cap[i].source == AUDIO_SRC_TEST || m->cap[i].source == AUDIO_SRC_MONITOR)) return true;
    return false;
}

bool mix_wants_capture(const struct mixer *m)
{
    for (int i = 0; i < AUDIO_CAP_MAX; i++) if (m->cap[i].used && m->cap[i].source == AUDIO_SRC_DEVICE) return true;
    return false;
}

int mix_mic_owners(const struct mixer *m, int *owners, int max)
{
    int n = 0;
    for (int i = 0; i < AUDIO_CAP_MAX && n < max; i++)
        if (m->cap[i].used && m->cap[i].source == AUDIO_SRC_DEVICE) owners[n++] = m->cap[i].owner;
    return n;
}
