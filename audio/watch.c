/* Is the sound device still taking samples? A device can stop without saying so: the loudspeaker of the
 * machine that runs QEMU stops answering, or real hardware hangs. Programs take their time from how far a
 * stream has played, so the audio task must not stop with it: it then moves the streams by the monotonic
 * clock and drops the sound ("null output") until the device takes samples again. This file is the decision
 * and the arithmetic; audio.c does the work. Part of the mixer core: no kernel dependency. All times are
 * milliseconds of a clock that may wrap around. See docs/system/audio-design.md, "A device that stops". */
#include "mixer.h"

#define PERIOD_MS   (AUDIO_PERIOD_FRAMES * 1000 / AUDIO_RATE)

void watch_begin(struct snd_watch *w, uint32_t now)
{
    w->last_ms = w->base_ms = now;
    w->back = 0;
    w->retry_gap = WATCH_RETRY_MS;
    w->retry_ms = now + WATCH_RETRY_MS;
}

void watch_fail(struct snd_watch *w, uint32_t now)
{
    if (w->stalled) return;
    w->stalled = true;
    watch_begin(w, now);            /* the null output starts here: nothing is caught up */
}

void watch_round(struct snd_watch *w, uint32_t now, unsigned given_back)
{
    if (!w->stalled) {
        if (given_back) w->last_ms = now;
        else if ((uint32_t)(now - w->last_ms) >= WATCH_STALL_MS) watch_fail(w, now);
        return;
    }
    if (!given_back) return;
    /* a restarted device may take a few periods into buffers of its own and stop again: it has to go on */
    if ((uint32_t)(now - w->last_ms) >= WATCH_STALL_MS) w->back = 0;
    w->last_ms = now;
    w->back += given_back;
    if (w->back >= WATCH_BACK_PERIODS) w->stalled = false;
}

unsigned watch_due(struct snd_watch *w, uint32_t now)
{
    uint32_t n = (uint32_t)(now - w->base_ms) / PERIOD_MS;
    w->base_ms += n * PERIOD_MS;
    return n < WATCH_BURST ? n : WATCH_BURST;      /* after a pause of the whole machine: no flood */
}

bool watch_retry(struct snd_watch *w, uint32_t now)
{
    if (!w->stalled || (int32_t)(now - w->retry_ms) < 0) return false;
    w->retry_gap = w->retry_gap < WATCH_RETRY_MAX_MS / 2 ? w->retry_gap * 2 : WATCH_RETRY_MAX_MS;
    w->retry_ms = now + w->retry_gap;
    return true;
}
