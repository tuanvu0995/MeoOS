/* dsptest: self-test of sound for processes, /dev/dsp and /dev/mixer (audio/dev_dsp.c, docs/system/audio-design.md).
 * Run by tools/audio-qemu-test.py. Only in an image built with AUDIO=1.
 *   dsptest                       every request of the two device files, with a short tone
 *   dsptest tone <hz> <ms> [rate] play a sine through /dev/dsp (the test measures it in QEMU's recording)
 *   dsptest two                   two streams from one process, started together, for 2 s
 *   dsptest block                 play a tone for ever (to be killed from outside)
 *   dsptest rec [ms]              record from /dev/dsp and print the frames read, the frequency and the peak
 *   dsptest rec-wait              record until a read fails (the permission is withdrawn), then say so
 *   dsptest monitor               open /dev/dsp-monitor and read a little of what the system plays
 *   dsptest output                print where the sound goes: "output 0" (no device), 1 (ok) or 2 (stalled)
 * The manifest asks for the microphone, so a copy installed with "sandbox install dsptest mic" can be granted
 * and refused it; the copy in the system image is a system app and always may record. */
#include "c3os.h"
#include "testarch.h"   /* user/tests/arch/<arch>/ */
#include "c3sys.h"
#include "sandbox.h"
#include "../../sdk/audio/dsp_core.h"

/* the manifest: an ELF note "c3os" of type 1 (include/sandbox.h) */
static const struct { uint32_t namesz, descsz, type; char name[8]; struct sbx_manifest m; } manifest
    __attribute__((used, section(".note.c3os"), aligned(4))) =
    { 5, sizeof(struct sbx_manifest), SBX_NOTE_TYPE, SBX_NOTE_OWNER, { SBX_MANIFEST_VERSION, sizeof(struct sbx_manifest), SBX_BIT(SBX_MICROPHONE), 0, 0 } };

#define O_RDONLY    0           /* Linux values, as the open system call takes them */
#define O_WRONLY    1
#define O_NONBLOCK  04000
#define AT_FDCWD    (-100)
#define F_GETFL     3
#define F_SETFL     4
#define KERNEL_ADDR KERNEL_ADDRESS
#define AMP         16384

static int bad, count;
#define CHECK(what, ok) do { count++; if (ok) printf("  ok   %s\n", what); else { printf("  FAIL %s\n", what); bad++; } } while (0)

static int  dev_open(const char *path, int flags) { return (int)SC3(SYS_openat, AT_FDCWD, path, flags); }
static long ctl(int fd, uint32_t req, void *arg) { return SC3(SYS_ioctl, fd, req, arg); }
static long wr(int fd, const void *buf, unsigned long n) { return SC3(SYS_write, fd, buf, n); }

/* sin(2*pi * phase / 2^32) in Q15: the same fifth-order fit as the kernel's tone generator */
static int32_t isin(uint32_t phase)
{
    int32_t q = (int32_t)(phase >> 16);
    int32_t z = (q < 16384 ? q : q < 49152 ? 32768 - q : q - 65536) * 2;
    int32_t z2 = (z * z) >> 15;
    int32_t t = 20957 - ((z2 * 2286) >> 15);
    t = 51438 - ((z2 * t) >> 15);
    return (z * t) >> 15;
}

static int16_t buf[4096];

/* Write 'frames' mono frames of a sine; *phase carries on. Returns the frames written, or a negative errno. */
static long tone(int fd, uint32_t *phase, unsigned hz, unsigned rate, unsigned frames)
{
    uint32_t step = (uint32_t)(((uint64_t)hz << 32) / rate);
    unsigned done = 0;
    while (done < frames) {
        unsigned n = frames - done < 4096 ? frames - done : 4096;
        for (unsigned i = 0; i < n; i++, *phase += step) buf[i] = (int16_t)((isin(*phase) * AMP) >> 15);
        long r = wr(fd, buf, n * 2);
        if (r < 0) return done ? (long)done : r;
        done += (unsigned)r / 2;
        if ((unsigned)r < n * 2) break;
    }
    return done;
}

static int open_dsp(unsigned rate, int flags)
{
    int fd = dev_open("/dev/dsp", O_WRONLY | flags);
    int32_t v = (int32_t)rate, one = 1;
    if (fd < 0) return fd;
    if (ctl(fd, SNDCTL_DSP_SPEED, &v) != 0 || ctl(fd, SNDCTL_DSP_CHANNELS, &one) != 0) return -1;
    return fd;
}

static void test_mixer(void)
{
    int32_t v = 0, old = 0, mute = 0;
    int fd = dev_open("/dev/mixer", O_RDONLY);
    CHECK("open /dev/mixer", fd >= 0);
    if (fd < 0) return;
    CHECK("the master volume can be read", ctl(fd, SOUND_MIXER_READ_VOLUME, &old) == 0 && (old & 0xFF) <= 100 && (old >> 8) == (old & 0xFF));
    CHECK("DEVMASK names volume and microphone", ctl(fd, SOUND_MIXER_READ_DEVMASK, &v) == 0 && v == (1 | 1 << 7));
    v = 37 | 37 << 8;
    CHECK("write the volume (a system app may)", ctl(fd, SOUND_MIXER_WRITE_VOLUME, &v) == 0 && v == (37 | 37 << 8));
    v = 0;
    CHECK("... and it reads back", ctl(fd, SOUND_MIXER_READ_VOLUME, &v) == 0 && v == (37 | 37 << 8));
    v = 20 | 90 << 8;
    CHECK("the louder side counts", ctl(fd, SOUND_MIXER_WRITE_VOLUME, &v) == 0 && v == (90 | 90 << 8));
    CHECK("restore the volume", ctl(fd, SOUND_MIXER_WRITE_VOLUME, &old) == 0);
    CHECK("the output state can be read", ctl(fd, C3_MIXER_READ_OUTPUT, &v) == 0 && v >= 0 && v <= 2);
    CHECK("mute can be read", ctl(fd, C3_MIXER_READ_MUTE, &mute) == 0 && (mute == 0 || mute == 1));
    v = 1;
    CHECK("mute on", ctl(fd, C3_MIXER_WRITE_MUTE, &v) == 0 && v == 1);
    CHECK("mute off again", ctl(fd, C3_MIXER_WRITE_MUTE, &mute) == 0 && mute == 0);
    CHECK("the input volume can be read", ctl(fd, SOUND_MIXER_READ_MIC, &v) == 0 && (v & 0xFF) <= 100);
    CHECK("an unknown request is ENOTTY", ctl(fd, 0x1234, &v) == -C3_ENOTTY);
    CHECK("a kernel address is EFAULT", ctl(fd, SOUND_MIXER_READ_VOLUME, (void *)KERNEL_ADDR) == -C3_EFAULT);
    CHECK("no data: write is refused", wr(fd, &v, 4) < 0);
    SC1(SYS_close, fd);
}

static void test_dsp(void)
{
    struct oss_buf_info space;
    struct c3_dsp_pos a, b;
    int32_t v;
    uint32_t phase = 0;

    int fd = dev_open("/dev/dsp", O_WRONLY);
    CHECK("open /dev/dsp for writing", fd >= 0);
    if (fd < 0) return;

    /* format and buffer size, before the first write */
    v = 44100;
    CHECK("SPEED 44100", ctl(fd, SNDCTL_DSP_SPEED, &v) == 0 && v == 44100);
    v = 96000;
    CHECK("SPEED 96000 is not taken: 44100 stays", ctl(fd, SNDCTL_DSP_SPEED, &v) == 0 && v == 44100);
    v = 1;
    CHECK("CHANNELS 1", ctl(fd, SNDCTL_DSP_CHANNELS, &v) == 0 && v == 1);
    v = 0x1234;
    CHECK("SETFMT answers 16-bit little-endian", ctl(fd, SNDCTL_DSP_SETFMT, &v) == 0 && v == AFMT_S16_LE);
    v = 8 << 16 | 12;                           /* 8 fragments of 4096 bytes */
    CHECK("SETFRAGMENT asks for 32 KB", ctl(fd, SNDCTL_DSP_SETFRAGMENT, &v) == 0);
    CHECK("GETOSPACE: 32 KB were granted, all free", ctl(fd, SNDCTL_DSP_GETOSPACE, &space) == 0 &&
          space.fragstotal * space.fragsize == 32768 && space.bytes == 32768 && space.fragments == space.fragstotal);
    v = 50 | 50 << 8;
    CHECK("SETPLAYVOL 50", ctl(fd, SNDCTL_DSP_SETPLAYVOL, &v) == 0 && v == (50 | 50 << 8));
    v = 0;
    CHECK("GETPLAYVOL 50", ctl(fd, SNDCTL_DSP_GETPLAYVOL, &v) == 0 && v == (50 | 50 << 8));

    /* playing, and the position */
    CHECK("write half a second (waits for room)", tone(fd, &phase, 440, 44100, 22050) == 22050);
    v = 22050;
    CHECK("SPEED on an open stream changes nothing", ctl(fd, SNDCTL_DSP_SPEED, &v) == 0 && v == 44100);
    CHECK("GETPOS", ctl(fd, C3_DSP_GETPOS, &a) == 0 && a.played > 0 && a.time_us > 0 && a.delay > 0);
    sleep_ms(100);
    CHECK("GETPOS again", ctl(fd, C3_DSP_GETPOS, &b) == 0);
    uint64_t frames = b.played - a.played, us = b.time_us - a.time_us;
    printf("       %u frames in %u us\n", (unsigned)frames, (unsigned)us);
    CHECK("the position advances at the stream's rate", us > 50000 && frames * 1000000 / us > 44100 * 8 / 10
          && frames * 1000000 / us < 44100 * 12 / 10);
    CHECK("GETODELAY: something is still to be heard", ctl(fd, SNDCTL_DSP_GETODELAY, &v) == 0 && v > 0);

    /* pause keeps the buffer */
    v = 0;
    CHECK("SETTRIGGER 0 pauses", ctl(fd, SNDCTL_DSP_SETTRIGGER, &v) == 0);
    sleep_ms(50);
    ctl(fd, C3_DSP_GETPOS, &a);
    sleep_ms(200);
    ctl(fd, C3_DSP_GETPOS, &b);
    CHECK("paused: the position stands still and the buffer stays", b.played == a.played && b.queued == a.queued && b.queued > 0);
    CHECK("GETTRIGGER shows it", ctl(fd, SNDCTL_DSP_GETTRIGGER, &v) == 0 && v == 0);
    v = PCM_ENABLE_OUTPUT;
    CHECK("SETTRIGGER resumes", ctl(fd, SNDCTL_DSP_SETTRIGGER, &v) == 0);
    sleep_ms(100);
    ctl(fd, C3_DSP_GETPOS, &b);
    CHECK("resumed: the position moves again", b.played > a.played);

    /* without waiting */
    long fl = SC3(SYS_fcntl, fd, F_GETFL, 0);
    CHECK("fcntl sets O_NONBLOCK", fl >= 0 && SC3(SYS_fcntl, fd, F_SETFL, fl | O_NONBLOCK) == 0);
    long r = 0, total = 0;
    for (int i = 0; i < 40 && r >= 0; i++) { r = tone(fd, &phase, 440, 44100, 4096); if (r > 0) total += r; if (r < 4096) break; }
    CHECK("non-blocking writes fill the buffer and stop", total > 4096 && total <= 32768 / 2 + 4096);
    /* the device may take a period between two writes, which makes room again: fill that too */
    for (int i = 0; i < 8 && (r = wr(fd, buf, 4096)) >= 0; i++) {}
    CHECK("... then a write gives EAGAIN", r == -C3_EAGAIN);
    CHECK("GETOSPACE: less than a fragment is free", ctl(fd, SNDCTL_DSP_GETOSPACE, &space) == 0 && space.bytes < 2 * space.fragsize);

    /* reset drops the buffer */
    CHECK("RESET", ctl(fd, SNDCTL_DSP_RESET, NULL) == 0);
    sleep_ms(50);
    CHECK("after RESET nothing is queued and the buffer is free", ctl(fd, C3_DSP_GETPOS, &a) == 0 && a.queued == 0 &&
          ctl(fd, SNDCTL_DSP_GETOSPACE, &space) == 0 && space.bytes == 32768);

    /* a frame cut in two by the writes */
    CHECK("three bytes are taken (a frame and a half)", wr(fd, buf, 3) == 3);
    CHECK("... and one more byte completes the frame", wr(fd, buf, 1) == 1);
    sleep_ms(50);
    CHECK("both frames arrived", ctl(fd, C3_DSP_GETPOS, &b) == 0 && b.played + b.queued == a.played + 2);

    CHECK("back to waiting writes", SC3(SYS_fcntl, fd, F_SETFL, fl) == 0);
    CHECK("SYNC returns when all is played", tone(fd, &phase, 440, 44100, 4410) == 4410 && ctl(fd, SNDCTL_DSP_SYNC, NULL) == 0
          && ctl(fd, C3_DSP_GETPOS, &a) == 0 && a.queued == 0);
    CHECK("an unknown request is ENOTTY", ctl(fd, 0x1234, &v) == -C3_ENOTTY);
    CHECK("a kernel address is EFAULT", ctl(fd, SNDCTL_DSP_GETOSPACE, (void *)KERNEL_ADDR) == -C3_EFAULT);
    CHECK("reading from a playback descriptor is refused", SC3(SYS_read, fd, buf, 16) == -C3_EACCES);
    CHECK("close", SC1(SYS_close, fd) == 0);

    /* two at once, and every one closed again */
    int f1 = open_dsp(48000, 0), f2 = open_dsp(8000, 0);
    CHECK("two streams open at once", f1 >= 0 && f2 >= 0 && f1 != f2);
    CHECK("both take sound", tone(f1, &phase, 440, 48000, 4800) == 4800 && tone(f2, &phase, 440, 8000, 800) == 800);
    SC1(SYS_close, f1);
    SC1(SYS_close, f2);
}

/* How many more playback streams can be opened now. */
static int free_streams(void)
{
    int fd[16], n = 0;
    while (n < 16 && (fd[n] = open_dsp(48000, 0)) >= 0 && tone(fd[n], &(uint32_t){ 0 }, 440, 48000, 1) == 1) n++;
    if (n < 16 && fd[n] >= 0) SC1(SYS_close, fd[n]);
    for (int i = 0; i < n; i++) SC1(SYS_close, fd[i]);
    sleep_ms(200);
    return n;
}

/* Open first, format later; then another format on the same descriptor after a RESET. */
static void test_reformat(void)
{
    struct c3_dsp_pos a, b;
    uint32_t phase = 0;
    int32_t v;

    sleep_ms(1500);                             /* the streams of the checks before play out */
    int before = free_streams();
    int fd = dev_open("/dev/dsp", O_WRONLY);
    CHECK("open, no format yet", fd >= 0);
    if (fd < 0) return;
    sleep_ms(20);
    v = 44100;
    CHECK("SPEED later: 44100", ctl(fd, SNDCTL_DSP_SPEED, &v) == 0 && v == 44100);
    v = 1;
    CHECK("CHANNELS 1", ctl(fd, SNDCTL_DSP_CHANNELS, &v) == 0 && v == 1);
    CHECK("write at 44100", tone(fd, &phase, 440, 44100, 4410) == 4410);
    v = 48000;
    CHECK("without RESET the format stays", ctl(fd, SNDCTL_DSP_SPEED, &v) == 0 && v == 44100);
    CHECK("RESET", ctl(fd, SNDCTL_DSP_RESET, NULL) == 0);
    v = 48000;
    CHECK("after RESET: SPEED 48000", ctl(fd, SNDCTL_DSP_SPEED, &v) == 0 && v == 48000);
    v = 2;
    CHECK("... and CHANNELS 2", ctl(fd, SNDCTL_DSP_CHANNELS, &v) == 0 && v == 2);
    memset(buf, 0, sizeof(buf));        /* silence: the test's recording wants both sides alike */
    CHECK("write at 48000 stereo", wr(fd, buf, sizeof(buf)) == (long)sizeof(buf)
          && wr(fd, buf, sizeof(buf)) == (long)sizeof(buf));    /* 85 ms of sound */
    ctl(fd, C3_DSP_GETPOS, &a);
    sleep_ms(60);       /* the mixer takes 10 ms at a time: a period more or less is within the margin below */
    ctl(fd, C3_DSP_GETPOS, &b);
    uint64_t frames = b.played - a.played, us = b.time_us - a.time_us;
    CHECK("the position advances at the new rate", us > 10000 && frames * 1000000 / us > 48000 * 7 / 10
          && frames * 1000000 / us < 48000 * 13 / 10);
    v = 22050;
    CHECK("after a write the format stays again", ctl(fd, SNDCTL_DSP_SPEED, &v) == 0 && v == 48000);
    CHECK("close", SC1(SYS_close, fd) == 0);
    sleep_ms(1500);
    int after = free_streams();
    printf("       %d streams free before, %d after\n", before, after);
    CHECK("no stream is left behind", before > 0 && after == before);
}

/* Record 'ms' milliseconds, mono, and print what was heard. */
static int record(unsigned ms)
{
    int fd = dev_open("/dev/dsp", O_RDONLY);
    int32_t one = 1;
    if (fd < 0) { printf("rec: open failed (%d)\n", fd); return 1; }
    if (ctl(fd, SNDCTL_DSP_CHANNELS, &one) != 0 || one != 1) { printf("rec: CHANNELS failed\n"); return 1; }
    unsigned want = ms * 48, got = 0, crossings = 0, first = 0, last = 0;
    int peak = 0, prev = 0;
    while (got < want) {
        unsigned n = want - got < 4096 ? want - got : 4096;
        long r = SC3(SYS_read, fd, buf, n * 2);
        if (r <= 0) { printf("rec: read failed (%ld) after %u frames\n", r, got); return 1; }
        for (unsigned i = 0; i < (unsigned)r / 2; i++, got++) {
            int v = buf[i];
            if (got >= 480) {                   /* the first 10 ms may still be silence */
                if (prev < 0 && v >= 0) { if (!crossings++) first = got; last = got; }
                if (v > peak) peak = v;
                if (-v > peak) peak = -v;
            }
            prev = v;
        }
    }
    struct oss_buf_info in;
    long ispace = ctl(fd, SNDCTL_DSP_GETISPACE, &in);
    SC1(SYS_close, fd);
    unsigned hz100 = crossings > 1 ? (unsigned)((uint64_t)(crossings - 1) * 4800000 / (last - first)) : 0;
    printf("rec: %u frames, %u.%02u Hz, peak %d, ispace %s\n", got, hz100 / 100, hz100 % 100, peak, ispace == 0 ? "ok" : "FAILED");
    return 0;
}

int main(int argc, char **argv)
{
    uint32_t phase = 0;
    if (argc >= 2 && !strcmp(argv[1], "rec")) return record(argc > 2 ? (unsigned)atoi(argv[2]) : 500);
    if (argc == 2 && !strcmp(argv[1], "rec-wait")) {
        int fd = dev_open("/dev/dsp", O_RDONLY);
        if (fd < 0) { printf("rec-wait: open failed (%d)\n", fd); return 1; }
        unsigned got = 0;
        for (;;) {
            long r = SC3(SYS_read, fd, buf, sizeof(buf));
            if (r <= 0) { printf("rec-wait: read failed (%ld) after %u frames\n", r, got); return 3; }
            got += (unsigned)r / 4;
        }
    }
    if (argc == 2 && !strcmp(argv[1], "output")) {
        int32_t v = -1;
        int fd = dev_open("/dev/mixer", O_RDONLY);
        if (fd < 0 || ctl(fd, C3_MIXER_READ_OUTPUT, &v) != 0) { printf("output: cannot read\n"); return 1; }
        printf("output %d\n", (int)v);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "monitor")) {
        int fd = dev_open("/dev/dsp-monitor", O_RDONLY);
        if (fd < 0) { printf("monitor: open failed (%d)\n", fd); return 1; }
        long r = 0, total = 0;                              /* 100 ms of the mix, stereo; a read returns what is there */
        while (total < 4800 * 4) {
            unsigned long n = (unsigned long)(4800 * 4 - total);
            if ((r = SC3(SYS_read, fd, buf, n < sizeof(buf) ? n : sizeof(buf))) <= 0) break;
            total += r;
        }
        printf("monitor: open ok, read %ld bytes\n", total);
        int wr_fd = dev_open("/dev/dsp-monitor", O_WRONLY);
        printf("monitor: open for writing %s\n", wr_fd == -C3_EACCES ? "refused" : "NOT REFUSED");
        return r <= 0;
    }
    if (argc >= 4 && !strcmp(argv[1], "tone")) {
        unsigned hz = (unsigned)atoi(argv[2]), ms = (unsigned)atoi(argv[3]), rate = argc > 4 ? (unsigned)atoi(argv[4]) : 48000;
        int fd = open_dsp(rate, 0);
        if (fd < 0) { printf("dsptest: cannot open /dev/dsp (%d)\n", fd); return 1; }
        long r = tone(fd, &phase, hz, rate, (unsigned)((uint64_t)ms * rate / 1000));
        SC1(SYS_close, fd);                     /* the buffer plays out after the close */
        return r < 0;
    }
    if (argc == 2 && !strcmp(argv[1], "two")) {            /* two streams that start together: 440 Hz at 48 kHz, 1500 Hz at 8 kHz */
        int a = open_dsp(48000, 0), b = open_dsp(8000, 0);
        uint32_t pb = 0;
        if (a < 0 || b < 0) { printf("dsptest: cannot open /dev/dsp twice (%d, %d)\n", a, b); return 1; }
        for (int i = 0; i < 20; i++)                        /* 2 s, 100 ms of each at a time */
            if (tone(a, &phase, 440, 48000, 4800) != 4800 || tone(b, &pb, 1500, 8000, 800) != 800) return 1;
        SC1(SYS_close, a);
        SC1(SYS_close, b);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "block")) {
        int fd = open_dsp(48000, 0);
        if (fd < 0) { printf("dsptest: cannot open /dev/dsp (%d)\n", fd); return 1; }
        for (;;) if (tone(fd, &phase, 700, 48000, 4800) < 0) return 1;
    }
    if (argc != 1) { printf("usage: dsptest | dsptest tone <hz> <ms> [rate] | two | block | rec [ms] | rec-wait | monitor | output\n"); return 2; }
    test_mixer();
    test_dsp();
    test_reformat();
    printf(bad ? "dsptest: %d checks, %d FAILED\n" : "dsptest: %d checks, all passed\n", count, bad);
    return bad != 0;
}
