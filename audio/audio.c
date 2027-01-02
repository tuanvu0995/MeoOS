/* The audio layer's kernel side: the sound device, the "audio" task that mixes one period whenever the
 * device has room, and the calls in include/audio.h. The arithmetic is in the mixer core (mixer.h), which
 * this file wraps with one lock, memory and waiting. See docs/system/audio-design.md.
 *
 * Built only with "make AUDIO=1". Tested in QEMU by tools/audio-qemu-test.py; capture from the device's own
 * input has not run yet (QEMU's wav backend has none).
 *
 * Locking: 'lock' guards the mixer and every driver op. It is held for one period of mixing at most (tens
 * of microseconds), never while a task waits. The only thing an interrupt handler does is snddev_wake().
 * When the device stops taking samples, and on a machine without a sound device, the streams go on by the
 * clock and the sound is dropped (watch.c). */
#include "kernel.h"
#include "ksync.h"
#include "audio.h"
#include "privacy.h"
#include "settings.h"
#include "snddev.h"
#include "mixer.h"
#include "route.h"
#include "dsp_core.h"
#include "proc.h"
#include "driver.h"

#define NSTREAMS    (AUDIO_PLAY_MAX + AUDIO_CAP_MAX)
#define LINGER_MORE 2                   /* silent periods beyond the device's queue after the last stream closed */
#define NO_OWNER    (-1)                /* a stream that was closed with drain and now only plays out */
#define RELEASE_DRAIN 1
#define RELEASE_NOW   2

static struct mixer mx;
static struct rmutex lock = RMUTEX_INIT;
static struct snddev *dev;
static sem_t wake;                      /* the device has room or data, or a stream or tone was started */
static sem_t waitq[NSTREAMS];           /* a task waiting for room (playback) or for frames (capture) */
static bool waiting[NSTREAMS];
static uint32_t owner_serial[NSTREAMS]; /* with the stream's owner: that exact task, not a later one in its slot */
static bool detached[NSTREAMS];         /* opened for a file descriptor: any task may use it, only audio_release() closes it */
static volatile uint8_t release[NSTREAMS];  /* audio_release() asked for a close: RELEASE_DRAIN or RELEASE_NOW */
static size_t ring_bytes[NSTREAMS];     /* size of each open stream's buffer, and their sum */
static size_t ring_total;
/* The capture streams that descriptors opened: who records (the app id and user of the process that opened
 * the device), for the permission and for /proc/audio. See struct dsp_recorder in dsp_core.h. */
static struct dsp_recorder cap_owner[AUDIO_CAP_MAX];
static uint32_t perm_seen;              /* audio_perm_version() the permissions were last checked at */
static uint32_t settings_seen;          /* settings_version() the gains were last read at */
#define PORTS_MS    500                 /* how often the outputs are looked at */
/* The outputs as of the last look. ports_lock guards only the copy: the display server reads it, and must not wait
 * for the audio task, which holds `lock` while it talks to the hardware. */
static struct audio_port ports[AUDIO_PORT_MAX];
static int nports;
static struct rmutex ports_lock = RMUTEX_INIT;
static struct route route;
static uint64_t ports_us;
static int quiet;                       /* periods rendered since nothing wanted to play */
static bool primed;                     /* the device was filled at least once since it started */
static bool refused;                    /* the device refused to start: do not retry until something is opened */
static int16_t period[AUDIO_PERIOD_SAMPLES];
static struct snddev no_device;          /* stands in on a machine without a sound device */
static struct snd_watch watch;          /* does the device still take samples? */
static bool outputting;                 /* sound is being made, for the device or for the null output */
static int slots_free;                  /* periods the device had room for when the last round ended */
#ifdef C3_TESTS
static bool fault;                      /* test switch: behave as if the device gave nothing back */
static volatile bool deaf;              /* test switch: behave as if the device raised no interrupt */
#endif

static int me(void) { return current_task->app ? current_task->app : current_task->id; }

/* The caller's open stream, or NULL. Lock held. */
static struct mix_stream *mine(int handle)
{
    struct mix_stream *s = mix_stream(&mx, handle);
    return s && (s->owner == me() || detached[handle]) ? s : NULL;
}

static void set_running(unsigned dir, bool on)
{
    if (on == !!(dev->running & dir)) return;
    if (!on) {
        dev->ops->stop(dev, dir);
        dev->running &= ~dir;
    } else if (!refused) {
        if (dev->ops->start(dev, dir) == 0) { dev->running |= dir; if (dir == SNDDEV_PLAY) { primed = false; slots_free = (int)dev->queue; } }
        else { refused = true; kprintf("[audio] %s: the device did not start\n", dev->driver); }
    }
}

static void close_stream(int handle, bool drain);

/* Without the process layer nobody is sandboxed and nothing is ever withdrawn; audio/dev_dsp.c replaces
 * these two with the sandbox's answers. */
__attribute__((weak)) uint32_t audio_perm_version(void) { return 0; }
__attribute__((weak)) bool audio_perm_allowed(const char *app_id, int uid) { return true; }

/* THE ONE PLACE where recording starts and ends for an app, whatever the reason (close, process exit,
 * permission withdrawn, the stream's slot freed). The privacy indicator (include/privacy.h) is told from here
 * and nowhere else; its calls never sleep, so they are fine under the audio lock. Only the device's input is
 * reported: a system app that reads the monitor of the output does not light a sign. */
static void recording(struct dsp_recorder *o, bool on)
{
    if (o->active == on) return;
    o->active = on;
    if (on) privacy_begin(PRIV_MICROPHONE, o->name, o->uid);
    else privacy_end(PRIV_MICROPHONE, o->name, o->uid);
}

/* Lock held. A grant changed somewhere: every sandboxed recorder is asked about again, with the app id and
 * the user it was opened with (dsp_recheck). */
static void check_permissions(void)
{
    uint32_t v = audio_perm_version();
    if (v == perm_seen) return;
    perm_seen = v;
    struct dsp_recorder before[AUDIO_CAP_MAX];
    memcpy(before, cap_owner, sizeof(before));
    for (int i = 0; i < AUDIO_CAP_MAX; i++) if (!mix_stream(&mx, AUDIO_PLAY_MAX + i)) recording(&cap_owner[i], false);
    unsigned lost = dsp_recheck(cap_owner, AUDIO_CAP_MAX, audio_perm_allowed);
    for (int i = 0; i < AUDIO_CAP_MAX; i++) {
        if (!(lost & 1u << i)) continue;
        int h = AUDIO_PLAY_MAX + i;
        cap_owner[i].active = before[i].active;     /* so that recording() sees the change and reports the end */
        recording(&cap_owner[i], false);
        mix_revoke(&mx, h);                         /* no more frames, the buffered ones are gone */
        kprintf("[audio] %s lost the microphone permission: recording stopped\n", cap_owner[i].name);
        if (waiting[h]) { waiting[h] = false; sem_post(&waitq[h]); }
    }
}

/* Volume, mute and balance are system settings (docs/system/settings.md): read them again when any setting changed */
static void apply_settings(void)
{
    uint32_t v = settings_version();
    if (v == settings_seen) return;
    settings_seen = v;
    mix_set_output(&mx, setting_get_int("sound.output.volume", AUDIO_DEFAULT_VOLUME), setting_get_int("sound.output.mute", 0),
                   setting_get_int("sound.output.balance", 0));
    mix_set_input(&mx, setting_get_int("sound.input.volume", 80));
    mix_set_alert(&mx, setting_get_int("sound.alert.volume", 70));
}

/* Look at the outputs and use the one the rule names (route.h). Lock held, in the audio task. */
static void apply_ports(bool now)
{
    uint64_t us = platform_time_us();
    if (!now && route.looked && us - ports_us < PORTS_MS * 1000) return;
    ports_us = us;
    struct audio_port look[AUDIO_PORT_MAX];
    int n = 0;
    if (dev->ops->ports) {
        n = dev->ops->ports(dev, look, AUDIO_PORT_MAX);
    } else if (dev != &no_device) {
        look[0] = (struct audio_port){ .id = 1, .kind = AUDIO_PORT_SPEAKERS, .place = AUDIO_PLACE_BUILTIN, .plugged = 1 };
        n = 1;
    }
    char saved[AUDIO_PORT_KIND_LEN];
    if (setting_get_str("sound.output.device", saved, sizeof(saved)) < 0) strlcpy(saved, "auto", sizeof(saved));
    uint8_t before = route.current;
    bool first = !route.looked;
    unsigned id = route_pick(&route, look, n, saved);
    for (int i = 0; i < n; i++) look[i].current = look[i].id == id;
    rmutex_lock(&ports_lock);
    memcpy(ports, look, (size_t)n * sizeof(*ports));
    nports = n;
    rmutex_unlock(&ports_lock);
    if ((first || id != before) && dev->ops->route) dev->ops->route(dev, id);
}

int audio_ports(struct audio_port *list, int max)
{
    if (!dev) return 0;
    rmutex_lock(&ports_lock);
    int n = nports < max ? nports : max;
    memcpy(list, ports, (size_t)n * sizeof(*list));
    rmutex_unlock(&ports_lock);
    return n;
}

int audio_port_select(int id)
{
    if (!dev) return AUDIO_E_INVAL;
    bool unhold;
    rmutex_lock(&ports_lock);
    const char *name = route_choose(ports, nports, id, &unhold);
    rmutex_unlock(&ports_lock);
    if (!name) return AUDIO_E_INVAL;
    if (unhold) setting_set_int("sound.output.hdmi", 1);    /* chosen by hand: the switch is on again */
    setting_set_str("sound.output.device", name);
    sem_post(&wake);                    /* the audio task applies it */
    return 0;
}

/* Mix the next period and hand it to the device if it has room ('space'), else drop it. Returns the room
 * that is left. */
static int render(bool play, int space)
{
    mix_render(&mx, period, AUDIO_PERIOD_FRAMES);
    if (!play && quiet < 1000000) quiet++;          /* a kept stream plays silence for ever */
    if (space > 0 && dev->ops->play(dev, period) == 0) { dev->periods++; space--; }
    return space;
}

/* The playback side of one round. The device sets the pace while it gives periods back; when it has stopped
 * doing that, the monotonic clock does. Lock held. */
static void output(bool play)
{
    uint32_t now = (uint32_t)(platform_time_us() / 1000);
    if (!outputting) { outputting = true; watch_begin(&watch, now); }
    bool was = watch.stalled, running = dev->running & SNDDEV_PLAY;
    if (!running) watch_fail(&watch, now);                  /* it refused to start */
    int space = running ? dev->ops->play_space(dev) : 0;
#ifdef C3_TESTS
    if (fault && space > slots_free) space = slots_free;
#endif
    watch_round(&watch, now, space > slots_free ? (unsigned)(space - slots_free) : 0);
    if (!watch.stalled) {
        if (space >= (int)dev->queue && primed) dev->xruns++;  /* nothing was queued any more (see snddev.h) */
        primed = true;
        while (space > 0) {
            int left = render(play, space);
            if (left == space) break;                       /* a device error */
            space = left;
        }
    } else {
        for (unsigned n = watch_due(&watch, now); n; n--) space = render(play, space);
    }
    slots_free = space;
    if (watch.stalled != was)
        kprintf("[audio] %s: %s\n", dev->driver, watch.stalled ? "the device takes no sound; playing on without output"
                                                              : "the device takes sound again");
    if (watch.stalled && watch_retry(&watch, now)) {
        set_running(SNDDEV_PLAY, false);
        refused = false;
        set_running(SNDDEV_PLAY, true);
    }
}

/* One round of the audio task. Lock held. */
static void pump(void)
{
    apply_settings();
    static uint32_t ports_seen;         /* a changed setting is applied at once */
    bool changed = settings_version() != ports_seen;
    ports_seen = settings_version();
    apply_ports(changed);
    check_permissions();
    /* a task that ended (or was killed) without closing its streams: close them for it */
    for (int h = 0; h < NSTREAMS; h++) {
        struct mix_stream *s = mix_stream(&mx, h);
        if (!s) continue;
        if (release[h]) close_stream(h, release[h] == RELEASE_DRAIN);       /* its descriptor was closed */
        else if (s->owner != NO_OWNER && !detached[h] && !task_alive(s->owner, owner_serial[h])) close_stream(h, false);
    }
    bool play = mix_wants_play(&mx);
    if (play) quiet = 0;
    set_running(SNDDEV_PLAY, play || dev->keep || ((dev->running & SNDDEV_PLAY) && quiet < (int)dev->queue + LINGER_MORE));
    set_running(SNDDEV_CAPTURE, (dev->caps & SNDDEV_CAPTURE) && mix_wants_capture(&mx));

    if ((dev->running & SNDDEV_PLAY) || play) output(play);
    else outputting = false;
    if (dev->running & SNDDEV_CAPTURE)
        while (dev->ops->capture(dev, period) == 1) mix_capture(&mx, AUDIO_SRC_DEVICE, period, AUDIO_PERIOD_FRAMES);

    for (int h = 0; h < NSTREAMS; h++) {
        struct mix_stream *s = mix_stream(&mx, h);
        if (s && s->owner == NO_OWNER && mix_idle(&mx, h)) close_stream(h, false);      /* drained: gone */
        if (waiting[h]) { waiting[h] = false; sem_post(&waitq[h]); }
    }
}

static void audio_task(void *arg)
{
    for (;;) {
        /* running: the timeout only matters if an interrupt got lost, or the device has to be polled; stopped:
         * nothing to do until woken; null output: no interrupt comes, so the task keeps the time itself */
        sem_wait_timeout(&wake, outputting && watch.stalled ? 10 : !dev->running ? (dev->ops->ports ? PORTS_MS : 10000)
                                : dev->poll_ms ? dev->poll_ms : 100);
        if (dev->ops->look) dev->ops->look(dev);
        rmutex_lock(&lock);
        pump();
        rmutex_unlock(&lock);
    }
}

int snddev_register(struct snddev *d)
{
    if (dev || !d || !d->ops || !d->ops->start || !d->ops->stop || !d->ops->play_space || !d->ops->play) return -1;
    if ((d->caps & SNDDEV_CAPTURE) && !d->ops->capture) return -1;
    d->running = 0;
    d->periods = d->xruns = 0;
    if (!d->queue) d->queue = SNDDEV_QUEUE;
    sem_init(&wake, 0);
    for (int h = 0; h < NSTREAMS; h++) sem_init(&waitq[h], 0);
    dev = d;
    if (task_create("audio", audio_task, NULL, 8192, 3, NULL) < 0) { dev = NULL; return -1; }
    sem_post(&wake);    /* look at the outputs and take the saved volume now, not after the first wait */
    if (d == &no_device) kprintf("[audio] no sound device: sound is dropped\n");
    else kprintf("[audio] %s%s\n", d->driver, (d->caps & SNDDEV_CAPTURE) ? ", with input" : "");
    return 0;
}

void snddev_wake(struct snddev *d)
{
#ifdef C3_TESTS
    if (deaf) return;
#endif
    sem_post(&wake);
}
struct snddev *snddev_get(void) { return dev; }

enum audio_output audio_output_state(void)
{
    if (!dev || dev == &no_device) return AUDIO_OUTPUT_NONE;
    return watch.stalled ? AUDIO_OUTPUT_STALLED : AUDIO_OUTPUT_OK;      /* one word: no lock */
}

#ifdef C3_TESTS
void audio_debug_fault(bool on)
{
    fault = on;
    if (!on) deaf = false;
    sem_post(&wake);
}

void audio_debug_deaf(void) { deaf = true; }
#endif

/* The stand-in of a machine without a sound device: it takes nothing, so programs play on the null output
 * (watch.c) and their positions go on as they would with a loudspeaker. */
static int  no_start(struct snddev *d, unsigned dir) { return 0; }
static void no_stop(struct snddev *d, unsigned dir) {}
static int  no_space(struct snddev *d) { return 0; }
static int  no_play(struct snddev *d, const int16_t *p) { return -1; }
static const struct snddev_ops no_ops = { no_start, no_stop, no_space, no_play, NULL, NULL };
static struct snddev no_device = { .driver = "none", .caps = SNDDEV_PLAY, .ops = &no_ops };

void audio_init(void)
{
    mix_init(&mx);
    drivers_start(DRIVER_SOUND);    /* each registers itself if the machine has its device: the first one wins */
    if (dev) return;
    watch.stalled = true;   /* from the first sound on: there is nothing to wait for */
    snddev_register(&no_device);
}

static int open_stream(bool capture, const struct audio_format *fmt, int source, size_t wanted, bool detach)
{
    if (!dev || (capture && source == AUDIO_SRC_DEVICE && !(dev->caps & SNDDEV_CAPTURE))) return AUDIO_E_NODEV;
    rmutex_lock(&lock);
    size_t bytes = dsp_ring_grant(wanted, ring_total);      /* what is left of AUDIO_RING_TOTAL may be less */
    void *buf = bytes ? kmalloc_owner(bytes, OWNER_KERNEL) : NULL;     /* freed by the close, also when the task has ended */
    int h = buf ? mix_open(&mx, capture, fmt, source, buf, bytes, me()) : AUDIO_E_NOMEM;
    if (h >= AUDIO_PLAY_MAX) memset(&cap_owner[h - AUDIO_PLAY_MAX], 0, sizeof(cap_owner[0]));
    if (h >= 0) {
        owner_serial[h] = tasks[me()].serial;
        detached[h] = detach;
        release[h] = 0;
        ring_bytes[h] = bytes;
        ring_total += bytes;
    }
    refused = false;
    rmutex_unlock(&lock);
    if (h < 0) kfree(buf);
    else sem_post(&wake);
    return h;
}

int audio_play_open(const struct audio_format *fmt, size_t ring_bytes)
{
    return open_stream(false, fmt, 0, ring_bytes, false);
}

int audio_capture_open(const struct audio_format *fmt, enum audio_source source, size_t ring_bytes)
{
    int h = open_stream(true, fmt, source, ring_bytes, false);
    if (h < 0 || source != AUDIO_SRC_DEVICE) return h;
    /* kernel code that records (the "record" command) shows as recording like a process does */
    rmutex_lock(&lock);
    struct dsp_recorder *o = &cap_owner[h - AUDIO_PLAY_MAX];
    strlcpy(o->name, tasks[me()].name, sizeof(o->name));
    o->uid = current_task->uid;
    recording(o, true);
    rmutex_unlock(&lock);
    return h;
}

int audio_play_open_fd(const struct audio_format *fmt, size_t ring_bytes)
{
    return open_stream(false, fmt, 0, ring_bytes, true);
}

int audio_capture_open_fd(const struct audio_format *fmt, enum audio_source source, size_t ring_bytes,
                          const char *name, bool sandboxed, int uid, bool microphone)
{
    int h = open_stream(true, fmt, source, ring_bytes, true);
    if (h < 0) return h;
    rmutex_lock(&lock);
    struct dsp_recorder *o = &cap_owner[h - AUDIO_PLAY_MAX];
    strlcpy(o->name, name, sizeof(o->name));
    o->sandboxed = sandboxed;
    o->uid = uid;
    if (microphone) recording(o, true);
    rmutex_unlock(&lock);
    return h;
}

int audio_read_now(int handle, void *data, size_t bytes)
{
    rmutex_lock(&lock);
    check_permissions();
    struct mix_stream *s = mine(handle);
    int n = !s || !s->capture ? AUDIO_E_INVAL : cap_owner[handle - AUDIO_PLAY_MAX].revoked ? AUDIO_E_DENIED
            : (int)mix_read(&mx, handle, data, bytes);
    rmutex_unlock(&lock);
    return n;
}

/* Called from any task, also the idle task (which must not wait for a lock): the audio task does the work */
void audio_release(int handle, bool drain)
{
    if (handle < 0 || handle >= NSTREAMS) return;
    release[handle] = drain ? RELEASE_DRAIN : RELEASE_NOW;
    sem_post(&wake);
}

int audio_write_now(int handle, const void *data, size_t bytes)
{
    rmutex_lock(&lock);
    struct mix_stream *s = mine(handle);
    int n = s && !s->capture ? (int)mix_write(&mx, handle, data, bytes) : AUDIO_E_INVAL;
    rmutex_unlock(&lock);
    return n;
}

int audio_pause(int handle, bool on)
{
    rmutex_lock(&lock);
    int r = mine(handle) ? mix_pause(&mx, handle, on) : AUDIO_E_INVAL;
    rmutex_unlock(&lock);
    return r;
}

int audio_flush(int handle)
{
    rmutex_lock(&lock);
    int r = mine(handle) ? mix_flush(&mx, handle) : AUDIO_E_INVAL;
    rmutex_unlock(&lock);
    return r;
}

int audio_stream_info(int handle, struct audio_stream_info *info)
{
    rmutex_lock(&lock);
    struct mix_stream *s = mine(handle);
    int r = s ? mix_position(&mx, handle, &info->played, &info->queued) : AUDIO_E_INVAL;
    if (r == 0) {
        info->time_us = platform_time_us();
        info->ring_bytes = (uint32_t)(s->ring.cap * sizeof(int16_t));
        info->free_bytes = (uint32_t)((s->ring.cap - s->ring.count) * sizeof(int16_t));
        /* the resampler, then the periods the device holds, in frames of this stream; a capture stream has none */
        info->delay = s->capture ? 0 : MIX_DELAY + (uint32_t)((uint64_t)dev->queue * AUDIO_PERIOD_FRAMES * s->rate / AUDIO_RATE);
    }
    rmutex_unlock(&lock);
    return r;
}

int audio_write(int handle, const void *data, size_t bytes)
{
    size_t done = 0;
    int stalled = 0;
    while (done < bytes) {
        rmutex_lock(&lock);
        struct mix_stream *s = mine(handle);
        if (!s || s->capture) { rmutex_unlock(&lock); return done ? (int)done : AUDIO_E_INVAL; }
        size_t frame = s->channels * sizeof(int16_t);
        size_t n = mix_write(&mx, handle, (const uint8_t *)data + done, bytes - done);
        bool playing = dev->running & SNDDEV_PLAY;
        if (!n) waiting[handle] = true;
        rmutex_unlock(&lock);
        done += n;
        if (n) { stalled = 0; continue; }
        if (bytes - done < frame) break;                     /* less than a frame is left */
        if (!sem_wait_timeout(&waitq[handle], 200) && (!playing || ++stalled >= 10)) break;
    }
    return (int)done;
}

int audio_read(int handle, void *data, size_t bytes)
{
    for (int tries = 0; ; tries++) {
        rmutex_lock(&lock);
        check_permissions();
        struct mix_stream *s = mine(handle);
        if (!s || !s->capture || bytes < s->channels * sizeof(int16_t)) { rmutex_unlock(&lock); return AUDIO_E_INVAL; }
        if (cap_owner[handle - AUDIO_PLAY_MAX].revoked) { rmutex_unlock(&lock); return AUDIO_E_DENIED; }
        size_t n = mix_read(&mx, handle, data, bytes);
        if (!n) waiting[handle] = true;
        rmutex_unlock(&lock);
        if (n || tries >= 5) return (int)n;
        sem_wait_timeout(&waitq[handle], 200);
    }
}

int audio_set_gain(int handle, int percent)
{
    rmutex_lock(&lock);
    int r = mine(handle) ? mix_set_gain(&mx, handle, percent) : AUDIO_E_INVAL;
    rmutex_unlock(&lock);
    return r;
}

/* Lock held */
static void close_stream(int handle, bool drain)
{
    struct mix_stream *s = mix_stream(&mx, handle);
    if (drain && !s->capture && !mix_idle(&mx, handle)) {
        mix_drain(&mx, handle);
        s->owner = NO_OWNER;            /* the audio task closes it when it has played out */
    } else {
        if (handle >= AUDIO_PLAY_MAX) recording(&cap_owner[handle - AUDIO_PLAY_MAX], false);
        kfree(mix_close(&mx, handle));
        ring_total -= ring_bytes[handle];
        ring_bytes[handle] = 0;
    }
    release[handle] = 0;
    if (waiting[handle]) { waiting[handle] = false; sem_post(&waitq[handle]); }
}

void audio_close(int handle, bool drain)
{
    rmutex_lock(&lock);
    if (mine(handle)) close_stream(handle, drain);
    rmutex_unlock(&lock);
    sem_post(&wake);                    /* the last stream: let the audio task stop the device */
}

void audio_close_owner(int task_id, bool capture_only)
{
    rmutex_lock(&lock);
    for (int h = 0; h < NSTREAMS; h++) {
        struct mix_stream *s = mix_stream(&mx, h);
        if (!s || s->owner != task_id) continue;
        if (capture_only && !(s->capture && s->source == AUDIO_SRC_DEVICE)) continue;
        close_stream(h, false);
    }
    rmutex_unlock(&lock);
    sem_post(&wake);
}

static int tone(const struct tone_step *steps, int n, bool loop, unsigned hz, unsigned ms)
{
    if (!dev) return AUDIO_E_NODEV;
    rmutex_lock(&lock);
    int h = mix_tone_start(&mx, steps, n, loop, hz, ms);
    refused = false;
    rmutex_unlock(&lock);
    if (h > 0) sem_post(&wake);
    return h;
}

int audio_alert_start(enum audio_alert id, bool loop)
{
    int n;
    const struct tone_step *steps = tone_alert(id, &n);
    return steps ? tone(steps, n, loop, 0, 0) : AUDIO_E_INVAL;
}

void audio_alert_stop(int handle)
{
    rmutex_lock(&lock);
    mix_tone_stop(&mx, handle);
    rmutex_unlock(&lock);
}

/* A notification was posted (gui/notify.c, which has already checked Do Not Disturb and the app's mute
 * switch). One sound per second at most, so a burst of notifications is one sound, not a pile of them. */
void audio_notify_sound(void)
{
    static uint32_t last;
    static bool any;
    if (!dev || !setting_get_int("sound.alert.notifications", 1)) return;
    rmutex_lock(&lock);
    bool due = tone_rate_ok(&last, &any, ticks, AUDIO_NOTIFY_GAP_MS);
    rmutex_unlock(&lock);
    if (due) audio_alert_start(AUDIO_ALERT_NOTIFICATION, false);
}

int audio_beep(unsigned hz, unsigned ms)
{
    int h = tone(NULL, 0, false, hz, ms);
    return h > 0 ? 0 : h;
}

bool audio_mic_active(void)
{
    rmutex_lock(&lock);
    bool on = mix_wants_capture(&mx);
    rmutex_unlock(&lock);
    return on;
}

int audio_mic_owners(int *owners, int max)
{
    rmutex_lock(&lock);
    int n = mix_mic_owners(&mx, owners, max);
    rmutex_unlock(&lock);
    return n;
}

/* /proc/audio: the device, the master gains and one line per open stream */
/* What /proc/audio may tell the calling process: an app learns of its own recorders and streams only. Lock held. */
static bool sees_recorder(const struct proc *viewer, const struct dsp_recorder *r)
{
    return !proc_confined(viewer) || (r->sandboxed && r->uid == current_task->uid && !strcmp(r->name, viewer->app_id));
}

static bool sees_stream(const struct proc *viewer, int owner)
{
    if (!proc_confined(viewer)) return true;
    if (owner == NO_OWNER) return false;                    /* draining: nobody can say whose it was */
    irq_state_t f = arch_irq_save();                        /* the owner must not be freed while we look */
    bool seen = proc_may_see(viewer, task_at(owner));
    arch_irq_restore(f);
    return seen;
}

int audio_proc(char *b, int max)
{
    const struct proc *viewer = proc_current();
    if (!dev) return ksnprintf(b, max, "device none\noutput none\n");
    rmutex_lock(&lock);
    apply_settings();
    int n = ksnprintf(b, max, "device %s running %u periods %u empty %u clipped %u\n", dev->driver, dev->running,
                      (unsigned)dev->periods, (unsigned)dev->xruns, (unsigned)mx.clipped);
    static const char *const outputs[] = { "none", "ok", "stalled" };
    n += ksnprintf(b + n, max - n, "output %s\n", outputs[audio_output_state()]);
    n += ksnprintf(b + n, max - n, "input %s\n", dev->caps & SNDDEV_CAPTURE ? "yes" : "no");
    static const char *const places[] = { "built-in", "rear", "front", "hdmi" };
    for (int i = 0; i < nports && n < max - 1; i++)
        n += ksnprintf(b + n, max - n, "port %u %s %s %s%s%s %s\n", ports[i].id,
                       route_kind_name((enum audio_port_kind)ports[i].kind), places[ports[i].place],
                       ports[i].plugged ? "plugged" : "empty", ports[i].current ? " current" : "",
                       ports[i].held ? " held" : "", ports[i].name);
    if (dev->ops->info) n += dev->ops->info(dev, b + n, max - n);
    n += ksnprintf(b + n, max - n, "gain left %d right %d input %d alert %d of %d\n", (int)mx.out_gain[0],
                   (int)mx.out_gain[1], (int)mx.in_gain, (int)mx.alert_gain, MIX_UNITY);
    int recorders = 0;
    for (int i = 0; i < AUDIO_CAP_MAX; i++)
        if (mix_stream(&mx, AUDIO_PLAY_MAX + i) && cap_owner[i].active && sees_recorder(viewer, &cap_owner[i])) recorders++;
    n += ksnprintf(b + n, max - n, "recording %d", recorders);
    for (int i = 0; i < AUDIO_CAP_MAX; i++)
        if (mix_stream(&mx, AUDIO_PLAY_MAX + i) && cap_owner[i].active && sees_recorder(viewer, &cap_owner[i]))
            n += ksnprintf(b + n, max - n, " %s(uid %d)", cap_owner[i].name, cap_owner[i].uid);
    n += ksnprintf(b + n, max - n, "\n");
    for (int h = 0; h < NSTREAMS && n < max - 1; h++) {
        struct mix_stream *s = mix_stream(&mx, h);
        if (!s || !sees_stream(viewer, s->owner)) continue;
        n += ksnprintf(b + n, max - n, "stream %d %s rate %u channels %u owner %d buffered %u xruns %u frames %u\n", h,
                       s->capture ? "capture" : "play", (unsigned)s->rate, (unsigned)s->channels, s->owner,
                       (unsigned)(s->ring.count / s->channels), (unsigned)s->xruns, (unsigned)s->frames);
    }
    rmutex_unlock(&lock);
    return n < max ? n : max - 1;
}
