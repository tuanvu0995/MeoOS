/* /dev/dsp, /dev/dsp-monitor and /dev/mixer for user processes: sound through file descriptors with the OSS
 * interface (docs/system/audio-design.md, "Device files"). The request numbers and the kernel-free logic are in
 * dsp_core.h.
 *
 * Tested in QEMU from a user process by tools/audio-qemu-test.py (user/apps/dsptest.c), except recording from
 * the device's own input and reading and writing on one descriptor.
 *
 * /dev/dsp is opened for writing (a playback stream), for reading (a capture stream) or both. Rate and
 * channels are set with ioctl before the first write or read; the stream is opened then and can not change
 * its format afterwards: close and open again. close() lets what was written play out.
 * Reading is recording: the open asks the sandbox for the microphone permission (perm_check: a system app
 * always may, a sandboxed app must hold it, and the user is asked on first use if the app has a window).
 * When the permission is withdrawn while the descriptor is open, the audio task stops feeding the stream
 * and the next read fails with EACCES. A capture stream is always 48 kHz; its source is the device's input,
 * or the kernel's test tone when the setting sound.input.device is "test".
 * /dev/dsp-monitor (read only) records what the system plays: system apps only.
 * /dev/mixer has no data, only ioctl: the master controls, which are the sound.* settings.
 *
 * The object lives as long as its descriptors (dup shares it) and is freed by the close, which may run in
 * the task that cleans up after a killed process: it only calls audio_release(), which never waits.
 * One descriptor is used by one thread at a time; two threads writing to the same one may mix their frames. */
#include "kernel.h"
#include "proc.h"
#include "c3os_syscall.h"
#include "audio.h"
#include "snddev.h"
#include "settings.h"
#include "sandbox.h"
#include "dsp_core.h"

#define O_ACCMODE_  3           /* Linux O_* values, as the open system call passes them on */
#define O_RDONLY_   0
#define O_WRONLY_   1
#define O_NONBLOCK_ 04000
#define SYNC_MS     10000       /* longest wait of SNDCTL_DSP_SYNC */
#define READ_TRIES  5           /* a waiting read gives up after this many seconds without a frame */
#define C3_ENODEV   19          /* Linux's number; include/c3os_syscall.h has no name for it yet */

struct dsp {
    int      handle;            /* the playback stream, or -1 while it is not open (yet) */
    int      cap;               /* the capture stream, or -1 */
    struct audio_format fmt;    /* of the playback stream; a capture stream has its channels and 48 kHz */
    size_t   wanted;            /* ring size asked for with SETFRAGMENT (0: default) */
    bool     can_read, can_write, monitor;
    bool     nonblock, paused;
    bool     reset;             /* a RESET and no write since: the format may change */
    bool     revoked;           /* the microphone permission was withdrawn: reads fail from now on */
    uint8_t  volume;            /* this stream's volume, 0..100 */
    bool     sandboxed;         /* who opened it: not a system app, */
    int      uid;               /* ... the user it ran as, */
    char     name[32];          /* ... and its app id (or the task's name) */
    struct dsp_join join;       /* a frame cut by two writes */
    struct dsp_join split;      /* a frame cut by two reads */
};

/* What audio/audio.c asks when a grant changed: may this app of this user still record? */
uint32_t audio_perm_version(void) { return sbx_version(); }
/* sbx_query: by app id, for that user, never a prompt, "denied" for an app that is gone */
bool audio_perm_allowed(const char *app_id, int uid) { return sbx_query(app_id, uid, SBX_MICROPHONE) == SBX_ALLOW; }

static long err(int audio_error)
{
    switch (audio_error) {
    case AUDIO_E_BUSY:  return -C3_EBUSY;
    case AUDIO_E_NODEV: return -C3_ENODEV;
    case AUDIO_E_NOMEM: return -C3_ENOMEM;
    }
    return -C3_EINVAL;
}

/* Open the stream with the format chosen so far. 0 or -errno. */
static long start(struct dsp *d)
{
    if (d->handle >= 0) return 0;
    int h = audio_play_open_fd(&d->fmt, d->wanted);
    if (h < 0) return err(h);
    d->handle = h;
    audio_set_gain(h, d->volume);
    if (d->paused) audio_pause(h, true);
    return 0;
}

/* A format before the stream is open, or between a RESET and the next write: the stream of the old format is then
 * given back (its fade plays out), and the descriptor opens one of the new format when it needs it. */
static void set_format(struct dsp *d, uint32_t rate, uint8_t channels)
{
    if (d->handle >= 0) {
        if (!d->reset) return;
        audio_release(d->handle, true);
        d->handle = -1;
    }
    d->fmt = (struct audio_format){ rate, channels };
}

static size_t sink_wait(void *ctx, const void *frames, size_t n)
{
    int r = audio_write(((struct dsp *)ctx)->handle, frames, n);
    return r > 0 ? (size_t)r : 0;
}

static size_t sink_now(void *ctx, const void *frames, size_t n)
{
    int r = audio_write_now(((struct dsp *)ctx)->handle, frames, n);
    return r > 0 ? (size_t)r : 0;
}

static long dsp_write(void *obj, const void *buf, size_t n)
{
    struct dsp *d = obj;
    if (!d->can_write) return -C3_EACCES;
    long r = start(d);
    if (r) return r;
    d->reset = false;
    size_t used = dsp_join_write(&d->join, d->fmt.channels * 2u, buf, n, d->nonblock ? sink_now : sink_wait, d);
    /* nothing taken: no room now (or paused with a full buffer), or the device stopped taking sound */
    if (used == 0 && n) return d->nonblock || d->paused ? -C3_EAGAIN : -C3_EIO;
    return (long)used;
}

/* Open the capture stream. 0 or -errno. */
static long cap_start(struct dsp *d)
{
    char device[16] = "";
    if (d->revoked) return -C3_EACCES;
    if (d->cap >= 0) return 0;
    /* the grant may have gone between the open and the first read */
    if (!d->monitor && d->sandboxed && !audio_perm_allowed(d->name, d->uid)) { d->revoked = true; return -C3_EACCES; }
    setting_get_str("sound.input.device", device, sizeof(device));
    enum audio_source source = d->monitor ? AUDIO_SRC_MONITOR : !strcmp(device, "test") ? AUDIO_SRC_TEST : AUDIO_SRC_DEVICE;
    struct audio_format fmt = { AUDIO_RATE, d->fmt.channels };
    int h = audio_capture_open_fd(&fmt, source, d->wanted, d->name, d->sandboxed, d->uid, !d->monitor);
    if (h < 0) return err(h);
    d->cap = h;
    return 0;
}

/* The permission is gone: give the stream back and remember why reads fail */
static void cap_revoked(struct dsp *d)
{
    audio_release(d->cap, false);
    d->cap = -1;
    d->revoked = true;
}

static size_t source_wait(void *ctx, void *frames, size_t n)
{
    struct dsp *d = ctx;
    for (int tries = 0; tries < READ_TRIES && d->cap >= 0; tries++) {      /* audio_read() waits a second at most */
        int r = audio_read(d->cap, frames, n);
        if (r > 0) return (size_t)r;
        if (r == AUDIO_E_DENIED) cap_revoked(d);
        else if (r < 0) break;
    }
    return 0;
}

static size_t source_now(void *ctx, void *frames, size_t n)
{
    struct dsp *d = ctx;
    int r = d->cap >= 0 ? audio_read_now(d->cap, frames, n) : 0;
    if (r == AUDIO_E_DENIED) cap_revoked(d);
    return r > 0 ? (size_t)r : 0;
}

static long dsp_read(void *obj, void *buf, size_t n)
{
    struct dsp *d = obj;
    if (!d->can_read) return -C3_EACCES;
    long r = cap_start(d);
    if (r) return r;
    size_t got = dsp_split_read(&d->split, d->fmt.channels * 2u, buf, n, d->nonblock ? source_now : source_wait, d);
    if (d->revoked) return -C3_EACCES;         /* also when a few bytes came before: nothing recorded leaves any more */
    if (got == 0 && n) return d->nonblock ? -C3_EAGAIN : -C3_EIO;
    return (long)got;
}

static long dsp_nonblock(void *obj, bool on)
{
    ((struct dsp *)obj)->nonblock = on;
    return 0;
}

static void dsp_close(void *obj)
{
    struct dsp *d = obj;
    if (d->handle >= 0) audio_release(d->handle, true);     /* what was written plays out */
    if (d->cap >= 0) audio_release(d->cap, false);
    kfree(d);
}

/* Read the int argument of a request, and write the result back */
static long get_int(struct proc *p, uint64_t arg, int32_t *v) { return copy_from_user(p, v, arg, sizeof(*v)) ? -C3_EFAULT : 0; }
static long put_int(struct proc *p, uint64_t arg, int32_t v) { return copy_to_user(p, arg, &v, sizeof(v)) ? -C3_EFAULT : 0; }

static long dsp_ioctl(void *obj, unsigned long req, uint64_t arg, struct proc *p)
{
    struct dsp *d = obj;
    struct audio_stream_info info;
    int32_t v = 0;
    long r;
    unsigned frame = d->fmt.channels * 2u;

    switch ((uint32_t)req) {
    /* ---- format: before the first write or after a RESET; otherwise the request only reports what is in effect ---- */
    case SNDCTL_DSP_SPEED:
        if ((r = get_int(p, arg, &v))) return r;
        if (!d->can_write) return put_int(p, arg, AUDIO_RATE);     /* recording is always 48 kHz */
        if (v >= AUDIO_RATE_MIN && v <= AUDIO_RATE) set_format(d, (uint32_t)v, d->fmt.channels);
        return put_int(p, arg, (int32_t)d->fmt.rate);
    case SNDCTL_DSP_CHANNELS:
        if ((r = get_int(p, arg, &v))) return r;
        if (d->cap < 0 && (v == 1 || v == 2)) set_format(d, d->fmt.rate, (uint8_t)v);
        return put_int(p, arg, d->fmt.channels);
    case SNDCTL_DSP_STEREO:
        if ((r = get_int(p, arg, &v))) return r;
        if (d->cap < 0 && (v == 0 || v == 1)) set_format(d, d->fmt.rate, (uint8_t)(v + 1));
        return put_int(p, arg, d->fmt.channels - 1);
    case SNDCTL_DSP_SETFMT:
    case SNDCTL_DSP_GETFMTS:
        return put_int(p, arg, AFMT_S16_LE);
    case SNDCTL_DSP_SETFRAGMENT:
        if ((r = get_int(p, arg, &v))) return r;
        if (d->handle < 0 && d->cap < 0) d->wanted = dsp_fragment_bytes((uint32_t)v);
        return 0;                           /* what was granted shows in GETOSPACE */
    case C3_DSP_GETOUTPUT:
        return put_int(p, arg, audio_output_state());
    case SNDCTL_DSP_GETCAPS:
        return put_int(p, arg, DSP_CAP_TRIGGER);
    case SNDCTL_DSP_POST:
        return 0;

    /* ---- this stream's volume, separate from the master ---- */
    case SNDCTL_DSP_SETPLAYVOL:
        if ((r = get_int(p, arg, &v))) return r;
        d->volume = (uint8_t)dsp_vol_unpack((uint32_t)v);
        if (d->handle >= 0) audio_set_gain(d->handle, d->volume);
        /* fall through */
    case SNDCTL_DSP_GETPLAYVOL:
        return put_int(p, arg, (int32_t)dsp_vol_pack(d->volume, d->volume));

    /* ---- pause that keeps the buffer ---- */
    case SNDCTL_DSP_SETTRIGGER:
        if ((r = get_int(p, arg, &v))) return r;
        d->paused = !(v & PCM_ENABLE_OUTPUT);
        if (d->handle >= 0) audio_pause(d->handle, d->paused);
        return 0;
    case SNDCTL_DSP_GETTRIGGER:
        return put_int(p, arg, d->paused ? 0 : PCM_ENABLE_OUTPUT);

    case SNDCTL_DSP_GETISPACE: {            /* recorded bytes waiting to be read */
        if (!d->can_read) return -C3_EINVAL;
        if ((r = cap_start(d))) return r;
        if (audio_stream_info(d->cap, &info) != 0) return -C3_EIO;
        uint32_t have = info.queued * frame + d->split.have;
        struct oss_buf_info b = { (int32_t)(have / (info.ring_bytes / 16)), 16, (int32_t)(info.ring_bytes / 16), (int32_t)have };
        return copy_to_user(p, arg, &b, sizeof(b)) ? -C3_EFAULT : 0;
    }
    }

    /* ---- everything below works on the open playback stream ---- */
    if (!d->can_write) return -C3_ENOTTY;
    if ((r = start(d))) return r;
    if (audio_stream_info(d->handle, &info) != 0) return -C3_EIO;
    switch ((uint32_t)req) {
    case SNDCTL_DSP_RESET:                  /* a seek or a stop: fade out, drop what is buffered */
        d->join.have = 0;
        d->reset = true;
        return audio_flush(d->handle) == 0 ? 0 : -C3_EIO;
    case SNDCTL_DSP_SYNC:                   /* wait until everything was played; a paused stream never is */
        for (int ms = 0; info.queued && !d->paused && ms < SYNC_MS; ms += 10) {
            task_sleep(10);
            if (audio_stream_info(d->handle, &info) != 0) return -C3_EIO;
        }
        return 0;
    case SNDCTL_DSP_GETBLKSIZE:
        return put_int(p, arg, (int32_t)(info.ring_bytes / 16));
    case SNDCTL_DSP_GETOSPACE: {
        struct oss_buf_info b = { (int32_t)(info.free_bytes / (info.ring_bytes / 16)), 16,
                                  (int32_t)(info.ring_bytes / 16), (int32_t)info.free_bytes };
        return copy_to_user(p, arg, &b, sizeof(b)) ? -C3_EFAULT : 0;
    }
    case SNDCTL_DSP_GETODELAY:
        return put_int(p, arg, (int32_t)((info.queued + info.delay) * frame + d->join.have));
    case SNDCTL_DSP_GETOPTR: {
        uint64_t bytes = info.played * frame;
        struct oss_count_info c = { (int32_t)(bytes & 0x7FFFFFFF), (int32_t)(bytes / (info.ring_bytes / 16) & 0x7FFFFFFF),
                                    (int32_t)(bytes % info.ring_bytes) };
        return copy_to_user(p, arg, &c, sizeof(c)) ? -C3_EFAULT : 0;
    }
    case C3_DSP_GETPOS: {                   /* frames and the clock from the same moment */
        struct c3_dsp_pos pos = { info.played, info.time_us, info.queued, info.delay };
        return copy_to_user(p, arg, &pos, sizeof(pos)) ? -C3_EFAULT : 0;
    }
    }
    return -C3_ENOTTY;
}

/* A restricted process keeps a playback stream, never one that can record */
static bool dsp_keep(void *obj)
{
    const struct dsp *d = obj;
    return !d->can_read && !d->monitor;
}

static const struct fdops dsp_ops = { .read = dsp_read, .write = dsp_write, .ioctl = dsp_ioctl, .close = dsp_close,
                                      .nonblock = dsp_nonblock, .keep = dsp_keep };

/* ---- /dev/mixer ---- */

static long mixer_ioctl(void *obj, unsigned long req, uint64_t arg, struct proc *p)
{
    const char *key = NULL;
    bool write = false, flag = false;
    int32_t v = 0;
    long r;
    switch ((uint32_t)req) {
    case C3_MIXER_READ_OUTPUT:      return put_int(p, arg, audio_output_state());
    case SOUND_MIXER_READ_DEVMASK:  return put_int(p, arg, 1 << 0 | 1 << 7);    /* volume and mic */
    case SOUND_MIXER_WRITE_VOLUME:  write = true;   /* fall through */
    case SOUND_MIXER_READ_VOLUME:   key = "sound.output.volume"; break;
    case SOUND_MIXER_WRITE_MIC:     write = true;   /* fall through */
    case SOUND_MIXER_READ_MIC:      key = "sound.input.volume"; break;
    case C3_MIXER_WRITE_MUTE:       write = true;   /* fall through */
    case C3_MIXER_READ_MUTE:        key = "sound.output.mute"; flag = true; break;
    default: return -C3_ENOTTY;
    }
    if (write) {
        /* these are system settings: the same right as the settings call (proc/sys_c3.c) */
        if (!p->is_system && (r = perm_check(p, PERM_SETTINGS_WRITE)) < 0) return r;
        if ((r = get_int(p, arg, &v))) return r;
        if (setting_set_int(key, flag ? v != 0 : dsp_vol_unpack((uint32_t)v)) != 0) return -C3_EINVAL;
    }
    v = setting_get_int(key, 0);
    return put_int(p, arg, flag ? v : (int32_t)dsp_vol_pack(v, v));
}

static const struct fdops mixer_ops = { NULL, NULL, mixer_ioctl, NULL };

long audio_dev_open(struct proc *p, const char *path, int flags)
{
    if (!strcmp(path, "/dev/mixer")) {
        int fd = proc_fd_install(p, &mixer_ops, (void *)&mixer_ops);   /* no state: any non-NULL object */
        if (fd >= 0) proc_fd(p, fd)->flags = (uint32_t)flags;
        return fd;
    }
    bool monitor = !strcmp(path, "/dev/dsp-monitor");
    if (!monitor && strcmp(path, "/dev/dsp")) return -C3_ENOENT;
    int acc = flags & O_ACCMODE_;
    bool can_read = acc != O_WRONLY_, can_write = acc != O_RDONLY_;
    long r;
    if (monitor) {
        /* what the system plays is other apps' sound: like the screen, for system apps only */
        if (can_write || !p->is_system) return -C3_EACCES;
    } else if (can_read && (r = perm_check(p, PERM_AUDIO)) < 0) {
        return r;                               /* the sandbox's own flow: asked on first use, refused without a window */
    }
    if (!snddev_get()) return -C3_ENODEV;
    struct dsp *d = kmalloc_owner(sizeof(*d), OWNER_KERNEL);            /* lives as long as the descriptor, not the task */
    if (!d) return -C3_ENOMEM;
    memset(d, 0, sizeof(*d));
    d->handle = d->cap = -1;
    d->fmt = (struct audio_format){ AUDIO_RATE, 2 };
    d->volume = 100;
    d->nonblock = (flags & O_NONBLOCK_) != 0;
    d->can_read = can_read;
    d->can_write = can_write;
    d->monitor = monitor;
    d->sandboxed = !p->is_system;
    d->uid = current_task->uid;
    strlcpy(d->name, p->app_id[0] ? p->app_id : current_task->name, sizeof(d->name));
    int fd = proc_fd_install(p, &dsp_ops, d);
    if (fd < 0) { kfree(d); return fd; }
    proc_fd(p, fd)->flags = (uint32_t)flags;
    return fd;
}
