/* Sound commands: beep, play, record, volume (docs/system/shell.md, docs/system/audio-design.md). Each runs as a task of its own
 * (APP), so Ctrl-C ends a long "play"; the audio task then closes the stream that task left open.
 * Built only with "make AUDIO=1", like the rest of audio/; tools/audio-qemu-test.py runs them in QEMU. */
#include "c3os.h"
#include "audio.h"
#include "settings.h"
#include "mixer.h"

#define CHUNK   4096        /* bytes read from the file and written to the stream at a time */

static const char *audio_strerror(int e)
{
    switch (e) {
    case AUDIO_E_BUSY:  return "too many sounds at once";
    case AUDIO_E_NODEV: return "no sound device";
    case AUDIO_E_NOMEM: return "out of memory";
    }
    return "bad argument";
}

/* beep [hz] [ms] | beep notification|alarm|error [loop] | beep stop <handle>
 * "loop" and "stop" are how the looping alarm of the kernel calls is tried and tested from a shell. */
APP(beep, "[<hz> [<ms>]] | notification|alarm|error [loop] | stop <handle>",
    "play a tone (default 440 Hz for 200 ms) or an alert; \"loop\" repeats it until \"stop\"")
{
    static const char *const alerts[AUDIO_ALERT_COUNT] = { "notification", "alarm", "error" };
    int r;
    if (argc > 3) return USAGE;
    if (argc == 3 && !strcmp(argv[1], "stop")) {
        audio_alert_stop(atoi(argv[2]));                    /* a tone that has ended: nothing happens */
        return 0;
    }
    for (int i = 0; argc > 1 && i < AUDIO_ALERT_COUNT; i++) {
        if (strcmp(argv[1], alerts[i])) continue;
        bool loop = argc == 3;
        if (loop && strcmp(argv[2], "loop")) return USAGE;
        r = audio_alert_start(i, loop);
        if (r < 0) { printf("beep: %s\n", audio_strerror(r)); return 1; }
        if (loop) printf("beep: looping, end it with: beep stop %d\n", r);    /* the tone outlives this task */
        return 0;
    }
    int hz = argc > 1 ? atoi(argv[1]) : 440, ms = argc > 2 ? atoi(argv[2]) : 200;
    if (hz < 20 || hz > 20000 || ms < 1 || ms > 10000) return USAGE;
    r = audio_beep((unsigned)hz, (unsigned)ms);
    if (r < 0) { printf("beep: %s\n", audio_strerror(r)); return 1; }
    return 0;
}

/* Read exactly n bytes; false at the end of the file or on an error */
static bool read_all(int fd, void *buf, uint32_t n)
{
    return vfs_read(fd, buf, n) == (int)n;
}

static uint32_t le32(const uint8_t *b) { return b[0] | b[1] << 8 | b[2] << 16 | (uint32_t)b[3] << 24; }

/* Read the header of a WAV file up to its samples: fills *fmt and *bytes (0: until the end of the file).
 * Only 16-bit PCM, like rust/c3apps/src/wav.rs. Returns NULL or what is wrong. */
static const char *wav_open(int fd, uint8_t *buf, struct audio_format *fmt, uint32_t *bytes)
{
    bool have_fmt = false;
    if (!read_all(fd, buf, 12) || memcmp(buf, "RIFF", 4) || memcmp(buf + 8, "WAVE", 4)) return "not a WAV file";
    for (;;) {
        if (!read_all(fd, buf, 8)) return "no sound in the file";
        uint32_t size = le32(buf + 4);
        if (!memcmp(buf, "data", 4)) {
            if (!have_fmt) return "damaged WAV file";
            *bytes = size;
            return NULL;
        }
        bool is_fmt = !memcmp(buf, "fmt ", 4);
        if (is_fmt && size < 16) return "damaged WAV file";
        size += size & 1;                                   /* chunks are padded to an even length */
        for (uint32_t done = 0; done < size; ) {            /* read the format, skip everything else */
            uint32_t n = size - done < CHUNK ? size - done : CHUNK;
            if (!read_all(fd, buf, n)) return "damaged WAV file";
            if (is_fmt && done == 0) {
                if ((buf[0] | buf[1] << 8) != 1 || (buf[14] | buf[15] << 8) != 16) return "only 16-bit PCM is supported";
                fmt->channels = buf[2];
                fmt->rate = le32(buf + 4);
                if (buf[3] || fmt->channels < 1 || fmt->channels > 2 || fmt->rate < AUDIO_RATE_MIN || fmt->rate > AUDIO_RATE)
                    return "only mono or stereo at 8000 to 48000 Hz is supported";
                have_fmt = true;
            }
            done += n;
        }
    }
}

/* play -t: a sine made here and sent through an ordinary stream, so the whole path (stream, resampler,
 * mixer, device) can be checked without a file. 0 Hz is silence: a stream that only keeps the device running. */
static int play_tone(int argc, char **argv, uint8_t *buf)
{
    int hz = argc > 2 ? atoi(argv[2]) : 440, ms = argc > 3 ? atoi(argv[3]) : 1000;
    struct audio_format fmt = { argc > 4 ? (uint32_t)atoi(argv[4]) : AUDIO_RATE, (uint8_t)(argc > 5 ? atoi(argv[5]) : 1) };
    if ((hz != 0 && hz < 20) || hz > 20000 || ms < 1 || ms > 60000) return USAGE;
    int h = audio_play_open(&fmt, 0);
    if (h < 0) { printf("play: %s\n", audio_strerror(h)); return 1; }
    uint32_t phase = 0, step = (uint32_t)(((uint64_t)hz << 32) / fmt.rate);
    uint32_t left = (uint32_t)((uint64_t)ms * fmt.rate / 1000);
    int16_t *s = (int16_t *)buf;
    while (left) {
        uint32_t n = left < CHUNK / 4 ? left : CHUNK / 4, k = 0;
        for (uint32_t i = 0; i < n; i++, phase += step) {
            int16_t v = (int16_t)((tone_sin(phase) * MIX_TONE_AMP) >> 15);
            s[k++] = v;
            if (fmt.channels == 2) s[k++] = v;
        }
        if (audio_write(h, s, k * sizeof(int16_t)) != (int)(k * sizeof(int16_t))) break;
        left -= n;
    }
    audio_close(h, true);
    return left ? 1 : 0;
}

APP(play, "<file.wav> | -t [<hz> [<ms> [<rate> [<channels>]]]]", "play a WAV file (16-bit PCM), or a test tone through a stream")
{
    if (argc < 2) return USAGE;
    uint8_t *buf = kmalloc(CHUNK);
    if (!buf) { printf("play: out of memory\n"); return 1; }
    if (!strcmp(argv[1], "-t")) return play_tone(argc, argv, buf);
    if (argc != 2) return USAGE;

    int fd = vfs_open(argv[1], VO_READ);
    if (fd < 0) { printf("play: %s: cannot open\n", argv[1]); return 1; }
    struct audio_format fmt = { 0, 0 };
    uint32_t left = 0;
    const char *err = wav_open(fd, buf, &fmt, &left);
    if (err) { printf("play: %s: %s\n", argv[1], err); vfs_close(fd); return 1; }
    int h = audio_play_open(&fmt, 0);
    if (h < 0) { printf("play: %s\n", audio_strerror(h)); vfs_close(fd); return 1; }

    bool all = left == 0;                                   /* a recording that was never finished */
    int r = 0;
    while (all || left) {
        uint32_t want = all || left > CHUNK ? CHUNK : left;
        int n = vfs_read(fd, buf, want);
        if (n <= 0) break;
        if (audio_write(h, buf, (size_t)n) < n - 3) { r = 1; break; }      /* up to 3 bytes of a cut frame may stay */
        if (!all) left -= (uint32_t)n;
    }
    audio_close(h, true);
    vfs_close(fd);
    return r;
}

static void put_le(uint8_t *b, uint32_t v, unsigned n)
{
    for (unsigned i = 0; i < n; i++) b[i] = (uint8_t)(v >> (8 * i));
}

/* record: the microphone into a WAV file, for trying it from a shell (also over SSH). The peak it prints says
 * whether anything was heard without listening to the file. The microphone sign is on while it records. */
APP(record, "<file.wav> [<seconds>]", "record the microphone (default 5 s, at most 60) and print the peak level (root)")
{
    if (argc < 2 || argc > 3) return USAGE;
    int seconds = argc > 2 ? atoi(argv[2]) : 5;
    if (seconds < 1 || seconds > 60) return USAGE;
    if (current_task->uid != 0) { printf("record: only root\n"); return 1; }
    uint8_t *buf = kmalloc(CHUNK);
    if (!buf) { printf("record: out of memory\n"); return 1; }

    struct audio_format fmt = { AUDIO_RATE, 2 };
    uint32_t bytes = (uint32_t)seconds * AUDIO_RATE * 4, done = 0;
    uint8_t head[44] = "RIFF....WAVEfmt ";
    put_le(head + 4, bytes + 36, 4);
    put_le(head + 16, 16, 4);
    put_le(head + 20, 1, 2);
    put_le(head + 22, fmt.channels, 2);
    put_le(head + 24, AUDIO_RATE, 4);
    put_le(head + 28, AUDIO_RATE * 4, 4);
    put_le(head + 32, 4, 2);
    put_le(head + 34, 16, 2);
    memcpy(head + 36, "data", 4);
    put_le(head + 40, bytes, 4);

    int fd = vfs_open(argv[1], VO_WRITE | VO_CREAT | VO_TRUNC);
    if (fd < 0) { printf("record: %s: cannot create\n", argv[1]); return 1; }
    int h = audio_capture_open(&fmt, AUDIO_SRC_DEVICE, 0);
    if (h < 0) { printf("record: %s\n", audio_strerror(h)); vfs_close(fd); return 1; }

    bool ok = vfs_write(fd, head, sizeof(head)) == (int)sizeof(head);
    int peak = 0;
    while (ok && done < bytes) {
        int n = audio_read(h, buf, bytes - done < CHUNK ? bytes - done : CHUNK);
        if (n <= 0) break;
        const int16_t *s = (const int16_t *)buf;
        for (int i = 0; i < n / 2; i++) {
            int v = s[i] < 0 ? -s[i] : s[i];
            if (v > peak) peak = v;
        }
        ok = vfs_write(fd, buf, (uint32_t)n) == n;
        done += (uint32_t)n;
    }
    audio_close(h, false);
    ok &= vfs_close(fd) == 0;
    printf("record: %u of %d ms, peak %d of 32767\n", (unsigned)(done / (AUDIO_RATE / 1000 * 4)), seconds * 1000, peak);
    if (!ok) printf("record: %s: cannot write\n", argv[1]);
    return ok && done == bytes ? 0 : 1;
}

#ifdef C3_TESTS
/* A test switch: see audio_debug_fault() */
APP(sndfault, "on|off|noirq",
    "test sound output: \"on\" behaves as if the device took no more samples, \"noirq\" as if it raised no "
    "interrupt (root)")
{
    if (argc != 2 || (strcmp(argv[1], "on") && strcmp(argv[1], "off") && strcmp(argv[1], "noirq"))) return USAGE;
    if (current_task->uid != 0) { printf("sndfault: only root\n"); return 1; }
    if (!strcmp(argv[1], "noirq")) audio_debug_deaf();
    else audio_debug_fault(!strcmp(argv[1], "on"));
    return 0;
}
#endif

APP(volume, "[<0-100> | mute | unmute]", "show or set the output volume")
{
    if (argc > 2) return USAGE;
    if (argc == 2) {
        int r;
        if (!strcmp(argv[1], "mute")) r = setting_set_int("sound.output.mute", 1);
        else if (!strcmp(argv[1], "unmute")) r = setting_set_int("sound.output.mute", 0);
        else if (argv[1][0] >= '0' && argv[1][0] <= '9') r = setting_set_int("sound.output.volume", atoi(argv[1]));
        else return USAGE;
        if (r != 0) return USAGE;
    }
    printf("volume %d%s\n", setting_get_int("sound.output.volume", AUDIO_DEFAULT_VOLUME),
           setting_get_int("sound.output.mute", 0) ? " (muted)" : "");
    return 0;
}
