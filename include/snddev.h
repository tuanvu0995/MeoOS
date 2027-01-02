/* Sound device layer: the one interface between sound drivers (virtio-sound, Intel HDA, USB audio, ...)
 * and the mixer. A driver never touches the mixer or an app: it fills in a struct snddev, registers it and
 * calls snddev_wake() from its interrupt handler; everything else happens when the audio task calls ops.
 * See docs/system/audio-design.md.
 *
 * Sound crosses this interface in one format only (include/audio.h): 48 kHz, signed 16-bit little-endian,
 * stereo, in periods of AUDIO_PERIOD_FRAMES frames (10 ms, 1920 bytes). A driver whose device wants another
 * format converts inside the driver.
 *
 * Every op is called from the audio task only, one at a time, so a driver needs no lock of its own between
 * its ops. An op may sleep for a short device command but must not wait for sound to be played. */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "audio.h"

#define SNDDEV_PLAY         1u      /* direction bits: caps, start(), stop() */
#define SNDDEV_CAPTURE      2u
#define SNDDEV_QUEUE        2       /* periods of playback a device holds unless it says otherwise (snddev.queue):
                                     * the latency the mixer adds */

struct snddev;

struct snddev_ops {
    /* Start one direction (SNDDEV_PLAY or SNDDEV_CAPTURE). After this the device raises interrupts.
     * Returns 0, or a negative value if the device refused (the stream then stays stopped). */
    int  (*start)(struct snddev *dev, unsigned dir);
    /* Stop one direction and drop what is still queued. After this the device raises no interrupt for
     * that direction: a system with no open stream uses no processor time for sound. */
    void (*stop)(struct snddev *dev, unsigned dir);
    /* How many more periods the device can take right now: 0..snddev.queue. */
    int  (*play_space)(struct snddev *dev);
    /* Queue one period (AUDIO_PERIOD_SAMPLES samples) for playback. Only called when play_space() > 0.
     * The samples are only valid during the call: copy them. Returns 0, or a negative value on a device
     * error. */
    int  (*play)(struct snddev *dev, const int16_t *period);
    /* Capture (may be NULL when caps has no SNDDEV_CAPTURE): copy one recorded period into 'period'.
     * Returns 1 if a period was copied, 0 if none is ready yet. */
    int  (*capture)(struct snddev *dev, int16_t *period);
    /* May be NULL: lines about the device for /proc/audio. Returns their length, below 'max'. */
    int  (*info)(struct snddev *dev, char *buf, int max);
    /* May both be NULL: the device has one output. ports() lists the outputs with what is plugged in now (id,
     * kind, place, plugged and name of struct audio_port), at most 'max', and returns how many; it is asked
     * every half second. route() makes one of them the output in use, 0: none; also while playing. */
    int  (*ports)(struct snddev *dev, struct audio_port *list, int max);
    /* May be NULL: called by the audio task before each round, without the layer's lock, for what takes long
     * (reading a monitor). ports() then answers from what this found. */
    void (*look)(struct snddev *dev);
    void (*route)(struct snddev *dev, unsigned id);
};

struct snddev {
    /* ---- set by the driver before snddev_register(), not changed afterwards ---- */
    const char *driver;             /* short name for people: "virtio-sound", "intel-hda" */
    unsigned    caps;               /* SNDDEV_PLAY | SNDDEV_CAPTURE: what the device can do */
    const struct snddev_ops *ops;
    void       *priv;               /* for the driver */
    unsigned    queue;              /* periods of playback the device holds; 0: SNDDEV_QUEUE */
    unsigned    poll_ms;            /* for a device whose interrupt may not come: while a direction runs, the
                                       audio task looks at it this often. 0: it raises interrupts. */

    /* ---- set by the driver at any time, from an op or before snddev_register() ---- */
    bool        keep;               /* keep playback started with nothing to play, sending silence: for an output
                                       that takes long to start sounding (a monitor) */

    /* ---- owned by the layer; drivers may read ---- */
    unsigned    running;            /* directions that are started */
    uint32_t    periods;            /* periods played since the device was registered */
    uint32_t    xruns;              /* times the audio task found nothing queued while playing. On hardware that
                                       plays straight from the queue this is an underrun. A device that
                                       takes the periods into a buffer of its own (virtio-sound in QEMU)
                                       empties the queue without any gap in the sound. */
};

/* Make the device the system's sound device. The struct must stay valid for ever (there is no
 * unregister yet). Call from a task at start-up. Returns 0, or -1 (a device is already registered, bad
 * arguments). */
int  snddev_register(struct snddev *dev);

/* The device finished a period, or has captured one: wake the audio task. Safe in an interrupt handler;
 * this is the only call a driver makes from one. */
void snddev_wake(struct snddev *dev);

/* The registered device, or NULL */
struct snddev *snddev_get(void);
