# Sound: design and state

How sound works in MeoOS: playback, recording, volume, alert tones, the microphone permission and the
Voice Recorder app. This is a design document: it describes the whole plan and says for each part whether
it exists. Code: `sdk/include/audio.h`, `include/snddev.h`, `audio/`, `drivers/vsnd.c`, `drivers/hda*.c`, `rust/c3apps/src/wav.rs`.

## State

| Part | State |
|---|---|
| Mixer core: streams, ring buffers, polyphase resampler, gains, mix, pause, flush, position, capture sources, tone generator (`audio/mixer.c`, `resample.c`, `tone.c`) | **Tested on the host** (`tools/audio-test.sh`) and **in QEMU** (`tools/audio-qemu-test.py`). |
| WAV reader and writer (`rust/c3apps/src/wav.rs`) | **Tested on the host**. Part of the crate; no app uses it yet. |
| Kernel side: sound device layer, the `audio` task, the calls in `sdk/include/audio.h` (`audio/audio.c`) | **Tested in QEMU** (ARM64): playback, recording from the test source and the monitor, descriptor-owned streams, clean-up of killed tasks and processes. Built only with `make AUDIO=1`. |
| virtio-sound driver (`drivers/vsnd.c`) | **Playback tested in QEMU 11.2.0** (ARM64, `virtio-sound-device`). **Capture queue never run with data**: QEMU's `wav` backend has no input. Not built or run on amd64. Built only with `make AUDIO=1`. |
| Shell commands `beep`, `play -t`, `volume`; `/proc/audio`; the volume settings (`audio/cmd_audio.c`, `audio/audio.c`) | **Tested in QEMU**, with the alert names of `beep`, `beep alarm loop` and `beep stop`. `play <file.wav>`: written, never run. Balance and input volume settings: only tested in the mixer core on the host. |
| Device files for processes: `/dev/dsp` playing and recording, `/dev/dsp-monitor`, `/dev/mixer` (`audio/dev_dsp.c`, `dsp_core.c`) | **Tested in QEMU** from a user process (`dsptest`: 63 checks of its own) and on the host for the kernel-free part. |
| Microphone permission through the sandbox: refused without a grant and without a prompt for a windowless process, allowed with a grant, withdrawn while recording; the monitor for system apps only; who records in `/proc/audio` | **Tested in QEMU.** The first-use prompt for an app with a window: never run (the test has no display). |
| A device that stops taking samples, and a machine without one: streams go on by the clock (`audio/watch.c`), state in `/proc/audio`, `/dev/mixer`, `/dev/dsp` | **Tested** on the host and **in QEMU** (`tools/audio-stall-test.py`), with a switch standing in for a stopped device. A host loudspeaker that really stops: seen once, before this existed; not re-run against it |
| Test in QEMU (`tools/audio-qemu-test.py`) | **Exists and passes**: 130 checks, two runs in a row. |
| Reporting to the [privacy indicator](../ui/privacy-indicator.md) (`include/privacy.h`): the device's input lights the microphone sign; the monitor lights none | **Tested in QEMU** with Voice Recorder (the kernel's test tone) |
| Alert tones: a posted notification plays the notification sound (`gui/notify.c` calls `audio_notify_sound()`) | **Tested in QEMU** (the sound, a burst, Do Not Disturb, the setting, a muted app, the alert volume); the one-per-second limit also on the host. Alarms from the service manager: **Planned** (the calls exist; the looping alarm is tested from the shell) |
| The sound control on the bar and the Sound page in System Settings ([The sound control](#the-sound-control)) | **Tested in QEMU** (`tools/sound-ui-test.py`); not on a real PC |
| Rust for apps: `rust/c3audio` (player, output with its clock, recorder, master volume), `recorder.rs` (the Voice Recorder's logic) | **Tested on the host**; run on MeoOS by Voice Recorder |
| [Voice Recorder](#voice-recorder) app (window, files, sound) | **Tested in QEMU** (`tools/recorder-test.py`); not on real hardware |
| Intel HDA driver, playback through the analog jacks (`drivers/hda*.c`, [Intel HDA](#intel-hda-drivershdac)) | **Tested on the host** and **in QEMU** (amd64, `ich9-intel-hda` with `hda-duplex`). **On real hardware** it has played music through the speakers of a MacBook Pro 13" Early 2015; on the PC only an earlier development build has played (over HDMI too, 2026-12-26), not this code. |
| HDMI sound: the display codec's side (`drivers/hda_hdmi.c`, [HDMI and DisplayPort](#hdmi-and-displayport)) and the graphics side on Intel Rocket Lake ([graphics side](../graphics/intel-gpu-design.md#11-hdmi-sound)) | **Heard on the tried PC** through an HDMI monitor. DisplayPort: **Planned** on the graphics side |
| Intel HDA recording (built-in microphone, else a microphone jack, else line-in; `drivers/hda_in.c`, `hda_capture.c`) and the `record` command | **Tested on the host** and **in QEMU** (`tools/audio-qemu-test.py --input`). **Not run on real hardware.** |
| Intel HDA jack detection for inputs, choosing an input, USB audio | **Planned** |

A default build (`make` without `AUDIO=1`) contains none of this (`make SOC=qemu-pc pc-image`, the stick of a real
PC, is the exception: it sets `AUDIO=1` unless `AUDIO=` is given): `audio/*.c`, `drivers/vsnd.c`, `drivers/hda*.c` and
`user/apps/dsptest.c` are left out, `init` does not call `audio_init()`, the open system call has no sound
hook, the `sound.*` settings and `/proc/audio` do not exist, and the microphone permission stays marked "not
enforced". **Checked** on the tree of these commits (base `d0683f9`): the default image builds without a
warning, has no sound symbol (`nm`: 0, against 70 in the sound image), no `-DCONFIG_AUDIO` in its build log,
boots to the shell, and there `beep`, `volume`, `dsptest`, `/proc/audio` and any `sound.` setting do not
exist. Whether Settings hides the microphone switch was not looked at on a screen; it follows from the flag.

| Image (ARM64, `c3os.elf`) | text | data | bss | file |
|---|---|---|---|---|
| default | 1 432 768 | 704 | 4 443 216 | 4 255 632 |
| `AUDIO=1` | 1 474 752 | 720 | 4 456 224 | 4 424 032 |
| difference | 41 984 | 16 | 13 008 | 168 400 |

The difference measured then included the test program `dsptest`, which is now in `TESTS=1` builds only, and
debug information in the file size.
The amd64 target was not built with `AUDIO=1` (the device files are left out there: they need the process
layer).

### What the runs in QEMU showed

- The driver's command sequence worked as designed from the first boot: `SET_PARAMS`, `PREPARE`, `START`,
  and `STOP`, `RELEASE`, with two 10 ms buffers and no data queued before `START`. No change to the driver
  or the audio task was needed in any run; every failure so far was in the test program or the test script.
- **QEMU empties the queue in bursts.** QEMU copies the queued periods into a buffer of its own and often
  returns both at once, so the audio task finds the queue empty in 4 to 14 % of the periods (40 to 374
  times per run, more when the host is busy). The recorded sound has no gap and no break in the wave. The
  counter (`empty` in `/proc/audio`) therefore is an underrun only on hardware that plays straight from the
  queue. Whether a backend that plays in real time (a loudspeaker) ever runs short with only 20 ms queued
  is **not verified**: the tests record to a file.
- **QEMU's `wav` backend starts its file anew** each time the guest starts the device again. The test keeps
  one silent stream open (`play -t 0 ...`) so the whole run is one recording.
- **QEMU's `wav` backend has no input** ("Can not open `virtio-sound.in' (no host audio driver)"): the device
  never fills a capture buffer, so the driver's capture queue has not carried data. A read from the
  device's input then ends with `EIO` after 5 s instead of hanging (checked). Recording is tested with the
  kernel's 440 Hz source.
- A read from a capture descriptor returns what is there (one period at first), like any device: programs
  loop. Two commands typed one after the other start 60 to 160 ms apart on a busy host, so "two streams at
  once" is tested from one process.

Measured by `tools/audio-qemu-test.py` (QEMU 11.2.0, ARM64, on base `d0683f9`; recording 48 kHz 16-bit
stereo, both channels equal; the host was heavily loaded, load average about 30):

| Sound | Length | Frequency | Level (expected) | Largest break in the wave | Gaps |
|---|---|---|---|---|---|
| `beep 440 2000`, volume 100, alert volume 70 | 1999.9 ms | 440.00 Hz | 8029 (8028) | 0.04 % of the peak | none |
| kernel stream 1000 Hz, 44.1 kHz mono, volume 50 | 1500.1 ms | 1000.00 Hz | 4096 (4096) | 0.07 % | none |
| two streams from one process: 440 Hz at 48 kHz and 1500 Hz at 8 kHz, volume 50 | 2001.4 ms | both present | 4096 and 4096 (4096 each) | not measured | none |
| a process through `/dev/dsp`: 880 Hz, 44.1 kHz mono, volume 50 | 1000.1 ms | 880.00 Hz | 4096 (4096) | 0.07 % | none |
| a player killed after one second | about 1 s of 700 Hz | | | | its stream was closed by the audio task |

| Other | Result |
|---|---|
| `dsptest`, every request of `/dev/dsp` and `/dev/mixer` from a process | 63 checks of its own, all passed; position: 4410 frames in 100 to 101 ms at 44.1 kHz |
| recording the test source for one second (a system app) | 48000 frames, 440.00 Hz, peak 16384 |
| a sandboxed copy without the permission, no window | open refused with `EACCES`; no prompt service started; the question stays "ask" |
| the same with the permission | records 440 Hz |
| permission switched off while it records | its read fails with `EACCES` 0.05 s after the command was typed; `/proc/audio` then shows nobody recording |
| `/dev/dsp-monitor` | a system app reads it; refused to the sandboxed copy; refused for writing |
| stream underruns, clipped samples, faults, restarts | none |

The alert sounds, measured the same way in a later run (QEMU 11.2.0, ARM64, host load average 36; output
volume 100, so the level follows `sound.alert.volume` alone). Each case lies between two marker beeps in the
recording; note times are from the first note of the case:

| Case | Heard (start + length in ms) | Level (expected) |
|---|---|---|
| a posted notification; four posted on one command line | one sound: 880 Hz 0+80, 1319 Hz 110+160 | 8024 to 8035 (8028) |
| Do Not Disturb, `sound.alert.notifications` off, a muted app, alert volume 0 | nothing (peak 0) | |
| alert volume 35, 100 | the notification sound | 2007 to 2009 (2007), 16376 to 16398 (16384) |
| `beep alarm` | 988 Hz 0+150, 250+150, 500+150 | 8026 (8028) |
| `beep error` | 392 Hz 0+120, 262 Hz 160+220 | 8019 to 8028 (8028) |
| `beep alarm loop`, `beep stop` 4.6 s after the start | 4 rounds, one every 1250 ms, then silence | |

The 1500 Hz tone from the 8 kHz stream now has its full level: with the cubic resampler of the first runs
it was 2 % low.

## Goals

Light, small, stable, fast, in that order of doubt. The budget, with what is known today:

| Goal | State |
|---|---|
| 20 to 30 ms from a write to the sound device | **not measured.** By construction: the mixer adds the two periods the device holds (20 ms) and the resampler 8 stream frames (0.17 to 1 ms); what QEMU or the hardware adds behind that is unknown. |
| Processor: a stream at 48 kHz costs almost nothing; a stream that needs rate conversion costs about 0.25 % of one core | **measured on the build machine only** (Apple M2 Pro, optimized host build): eight stereo 44.1 kHz streams took 1.96 % of one core, so 0.25 % each. Not measured on MeoOS; in the kernel there is no SIMD, and QEMU without hardware acceleration is many times slower. The earlier goal "under 1 % for 8 streams" holds only when most streams are 48 kHz, and is dropped in that form. |
| Memory: under 300 KB with 8 streams open at the default buffer size | **by calculation, about 170 KB** (below). Never more than about 430 KB in the worst case, because the buffers of all streams together are capped. Not measured in the running system. |
| No processor time at all when nothing plays and nothing records | **seen in QEMU**: `/proc/audio` shows the device stopped after the last stream; the task then only wakes every 10 s. Not measured as a number. |

Memory in detail (ARM64, `-O2`, files compiled alone):

| Part | Bytes |
|---|---|
| Code: mixer core with the resampler table 6.9 KB, device files 3.2 KB, kernel side about 5 KB, virtio-sound driver 2.9 KB, commands about 2 KB | about 20 KB |
| `struct mixer` (20 stream slots with their filter history, the 32-bit sum, a scratch period) | 10 KB (10 080) |
| Stack of the `audio` task | 8 KB |
| Driver buffers (four periods, queues) | about 8 KB |
| **Fixed, whether anything plays or not** | **about 46 KB** |
| Stream buffers: 16 KB each by default | 128 KB for 8 streams |
| Stream buffers at most (`AUDIO_RING_TOTAL`) | 384 KB |

The 10 KB of `struct mixer` is static and could shrink by about 2.5 KB if the filter history (128 bytes
per stream) were allocated with the stream; it is kept static because the mixer core allocates nothing.

What is deliberately left out: floating point, sample formats other than 16-bit, more than two channels,
rates above 48 kHz, compressed formats, effects, more than one sound device at a time.

## Layers

```
 apps (Rust)                       kernel code (notifications, clock)
   |  /dev/dsp, /dev/mixer,          |  audio_alert_start(id, loop), audio_alert_stop(handle),
   |  /dev/dsp-monitor  (Planned)    |  audio_beep(hz, ms)
   v                                 v
 sdk/include/audio.h   audio/audio.c: one lock, memory, waiting, the "audio" task
                         |
                   audio/mixer.c, resample.c, tone.c: the mixer core (pure arithmetic)
                         |
 include/snddev.h  struct snddev: start, stop, play_space, play, capture; snddev_wake()
                         |
 drivers/          vsnd.c (virtio-sound)    hda*.c (Intel HDA)    Planned: USB audio
```

- An app never talks to a driver and a driver never talks to an app or to the mixer core. This is the same
  split as the network (`include/netdev.h`).
- The mixer core has no kernel dependency: no tasks, no locks, no allocation, no floating point. The caller
  gives every stream its memory and holds one lock around every call. That is why the same code runs in
  the host tests.
- `audio/` is shared by every machine. There is no architecture or machine `#ifdef` in it.

## The system format

Inside the system all sound is **48 000 Hz, signed 16-bit little-endian, stereo, interleaved** (left,
right). A **frame** is one sample per channel (4 bytes). Sound moves in **periods** of 480 frames: 10 ms,
1920 bytes (`AUDIO_PERIOD_FRAMES`).

Streams that apps open may differ; the mixer converts:

| | Playback stream | Capture stream |
|---|---|---|
| Rate | 8000 to 48000 Hz, any value | 48000 Hz only |
| Channels | 1 or 2 | 1 or 2 (mono is the average of left and right) |
| Samples | signed 16-bit little-endian | the same |

## Sound device interface (`include/snddev.h`)

A driver fills in a `struct snddev` and calls `snddev_register()`. There is one sound device; a second
registration is refused: virtio-sound is looked for first, then Intel HDA. The first registration creates the `audio` task (priority 3, 8 KB stack). On a
machine without a sound device there is no task, and every open returns `AUDIO_E_NODEV`.

| Op | Contract |
|---|---|
| `start(dev, dir)` | start playback (`SNDDEV_PLAY`) or capture (`SNDDEV_CAPTURE`). 0, or negative if the device refused. Interrupts come only after this. |
| `stop(dev, dir)` | stop that direction and drop what is queued. No interrupt for it afterwards. |
| `play_space(dev)` | how many more periods the device takes now: 0 to `dev->queue`. |
| `play(dev, period)` | queue one period of 960 samples. Only called when `play_space() > 0`. The driver copies. |
| `capture(dev, period)` | copy one recorded period (always stereo); 1 if there was one, 0 if none is ready. |
| `info(dev, buf, max)` | optional: lines about the device for `/proc/audio`. |

Two numbers of `struct snddev` belong to the device:

| Field | Meaning |
|---|---|
| `queue` | periods of playback the device holds; 0 means `SNDDEV_QUEUE` (2). Intel HDA holds 4 |
| `poll_ms` | for a device whose interrupt may not come: while a direction runs, the audio task looks at it this often (Intel HDA: 5). 0 for a device that raises interrupts. Nothing is polled while nothing runs |

Rules for a driver:

- Every op is called from the `audio` task only, one at a time. A driver needs no lock between its ops and
  no task of its own.
- The interrupt handler acknowledges the device and calls `snddev_wake()`. That is the only call a driver
  makes from an interrupt, and the only call it makes into the audio layer besides `snddev_register()`.
- The device holds `queue` periods (virtio-sound: 2, 20 ms; Intel HDA: 4, 40 ms). That, and nothing else, is the
  latency the mixer adds.
- A device with another format (mono input, 44.1 kHz only) converts inside the driver.
- An op may sleep a few milliseconds for a device command. It must not wait for sound to be played.

## Mixer

### Streams

At most **16 playback** and **4 capture** streams (`AUDIO_PLAY_MAX`, `AUDIO_CAP_MAX`). A handle is 0..15
for playback and 16..19 for capture. One more stream gets `AUDIO_E_BUSY`.

Each stream has one ring buffer in its own format: 16 KB by default (`AUDIO_RING_MIN`), at most 128 KB on
request (`AUDIO_RING_MAX`), and all open streams together never more than 384 KB (`AUDIO_RING_TOTAL`: enough
for all twenty streams at the default plus one of them at 128 KB): a
stream that asks for more than is left gets what is left, and none if not even 16 KB is. 16 KB is 85 ms of
48 kHz stereo or one second of 8 kHz mono; 128 KB is 0.74 s of 44.1 kHz stereo. The memory is taken from
the kernel heap when the stream is opened and freed when it is closed.

The memory budget is in "Goals" above.

Life of a playback stream:

```
 open ──► idle ──write──► playing ──ring empty──► ringing out (16 silent frames) ──► idle ──write──► playing ...
                             │                                                   │
                             └── close(drain): plays what is left, then closes ◄─┘  close: gone at once
```

- **Underrun.** When the ring is empty while the stream plays, the mixer feeds silence and counts one
  underrun for that stream (`xruns`). A gap counts once, however long it lasts. Sound continues when data
  arrives. Running empty after `close(drain)` is the end of the stream, not an underrun.
- An idle stream costs nothing in the mix: it is skipped.
- **Start and stop of the device.** The first open stream (or alert tone) starts the device. When nothing
  is open any more, four more silent periods are played so the end of the last sound is heard, then the device
  is stopped: no interrupts, no processor time.

### Pause, flush and position

In the mixer core and tested on the host; no kernel call or device file uses them yet.

- **Pause** (`mix_pause`): the stream fades out over 5 ms (`MIX_FADE_STEP`), then adds nothing, keeps what is
  in its ring and counts no underrun. Resume fades in and plays on with the next frame: nothing is lost.
- **Flush** (`mix_flush`, for a seek or a stop): what is sounding fades out over 5 ms, then everything that
  was queued before the call is dropped. What is written after the call is kept and fades in when the old
  sound has gone, so a seek does not click. A stream that is paused or silent is emptied at once.
- **Position** (`mix_position`): `played`, the frames taken from the ring since the stream was opened, and
  `queued`, the frames written and not yet taken. A frame is heard 8 stream frames (the resampler) plus the
  device's queue (up to 20 ms) after it was taken. Frames dropped by a flush never count as played.

### One period

When the device has room, the `audio` task runs `mix_render()` once per free period:

1. Clear a 32-bit sum of 480 stereo frames.
2. For every playing stream: convert the next frames to 48 kHz stereo (below), multiply by the stream gain,
   add to the sum.
3. For every alert tone: generate the next 480 frames (mono, to both channels), multiply by the alert gain,
   add to the sum.
4. Multiply each channel by its master gain and limit to 16 bits (**saturating**: a sum that is too loud
   stops at the limit and never wraps around; such samples are counted in `clipped`). The limit is applied
   after the master volume, so sixteen loud streams at a low volume are not distorted.
5. Give the result to the monitor capture streams, and 480 frames of the test tone to the test capture
   streams.

All gains are Q15 integers (32768 is 1.0; there is no gain above 1.0). A gain of 1.0 is bit-exact.
The percent to gain curve is a square law: `gain = (percent / 100)^2`, so 50 is a quarter (-12 dB) and the
steps sound even. Balance -50..50 lowers one side linearly: at 25 the left channel is at half, at 50 it is
silent.

Volumes multiply: stream gain x master volume x balance; alert tones use alert volume x master volume x
balance. **Mute silences alerts too.**

### Rate and channel conversion (`audio/resample.c`)

A polyphase filter: every output frame is a weighted sum of the 16 stream frames around its position
(`MIX_TAPS`). The weights are a sinc low-pass at half the stream's rate under a Kaiser window (beta 8), in a
constant table of 33 rows x 16 coefficients (Q14, 1056 bytes; `audio/resample_tab.h`, generated by
`tools/gen-resample.py`): one row for each of 32 positions between two frames. The results of the two rows
next to the exact position are interpolated. The position advances by `rate / 48000` per output frame and is
kept as an exact fraction, so pitch does not drift. Streams never have a higher rate than the output, so
the one table serves every rate. Mono is copied to both channels.

- A stream at 48 kHz passes through **bit-exact** (the position is always on a frame).
- A constant level stays exactly that level: every row sums to 1.
- A stream is delayed by 8 of its own frames (`MIX_DELAY`): 0.17 ms at 48 kHz, 1 ms at 8 kHz.
- Each stream keeps its newest 16 frames (128 bytes); `struct mixer` grew from 7.5 to 9.8 KB with it.

**Why not the cubic it replaced.** The first version used a four-point cubic (Catmull-Rom). Most music is
44.1 kHz, and there the cubic was weak above a few kHz. Both were measured on the host the same way: a sine
through one stream, the tone fitted in the output; "rest" is everything in the output that is not the tone
(images and distortion together), relative to the tone.

| Stream | Tone | Cubic: level | Cubic: rest | Polyphase: level | Polyphase: rest |
|---|---|---|---|---|---|
| 44.1 kHz | 1 kHz | 0.00 dB | -82.0 dB | 0.00 dB | -82.7 dB |
| 44.1 kHz | 5 kHz | -0.03 dB | -46.5 dB | 0.00 dB | -79.6 dB |
| 44.1 kHz | 10 kHz | -0.38 dB | -26.4 dB | 0.00 dB | -77.2 dB |
| 44.1 kHz | 15 kHz | -1.65 dB | -13.8 dB | 0.00 dB | -73.4 dB |
| 44.1 kHz | 20 kHz | -4.44 dB | -3.8 dB | -2.01 dB | -11.7 dB |
| 8 kHz | 500 Hz | 0.00 dB | -62.8 dB | 0.00 dB | -85.0 dB |
| 8 kHz | 1 kHz | -0.04 dB | -43.8 dB | 0.00 dB | -80.1 dB |
| 8 kHz | 2 kHz | -0.55 dB | -23.5 dB | 0.00 dB | -76.2 dB |
| 8 kHz | 3 kHz | -2.32 dB | -10.6 dB | -0.07 dB | -42.2 dB |

(An 8 kHz stream cannot carry 5, 10 or 15 kHz; its tones are at the same fractions of its rate.)

Cost, measured on the build machine (an Apple M2 Pro, optimized build, not MeoOS): eight stereo streams at
44.1 kHz take 1.96 % of one core with the polyphase filter and 0.58 % with the cubic. Code for ARM64: 1.7 KB
against 0.7 KB, plus the 1 KB table. Streams at 48 kHz skip the filter and cost about nothing. Smaller
filters were tried and rejected: 12 taps gave -51 dB of rest at 15 kHz and 8 taps -31 dB, for only a third
less processor time.

Limit: above about 80 % of half the stream's rate (18 kHz for 44.1 kHz, 3.2 kHz for 8 kHz) the filter's
slope begins and images appear, as the 20 kHz row shows.

### Capture

A capture stream names its source (`enum audio_source`):

| Source | Frames come from | Clock |
|---|---|---|
| `AUDIO_SRC_DEVICE` | the device's input; the input volume is applied | the device's capture periods |
| `AUDIO_SRC_TEST` | a 440 Hz sine at half of full scale, made in the kernel | playback periods |
| `AUDIO_SRC_MONITOR` | the final mix, after master volume and mute | playback periods |

The test source exists so that automated tests need no microphone. A capture ring that is full drops the
whole period and counts an overrun (`xruns`). A monitor or test stream keeps the playback side of the device
running, because it is clocked by it.

### Alert tones (`audio/tone.c`)

Tones are generated in code: no files, no table, no app process. The sine is a fifth-order integer
polynomial (error below 0.03 % of full scale); every note starts at phase 0 and fades in and out over 5 ms,
so notes do not click. Peak level is half of full scale. Up to 4 tones play at the same time (`MIX_VOICES`).

| Alert | Notes |
|---|---|
| `AUDIO_ALERT_NOTIFICATION` | 880 Hz 80 ms, pause 30 ms, 1319 Hz 160 ms |
| `AUDIO_ALERT_ALARM` | three times 988 Hz 150 ms with 100 ms pauses, then 600 ms pause; meant to loop |
| `AUDIO_ALERT_ERROR` | 392 Hz 120 ms, pause 40 ms, 262 Hz 220 ms |

**Who may play them.** `audio_alert_start()` and `audio_alert_stop()` are kernel calls for any kernel task
(not from an interrupt: they take the audio lock), with no app process and also while the session is
locked; the service manager will use them for alarms that loop until stopped. There is no system call for
them, so a process, sandboxed or not, cannot start or loop an alert. The only sound an app can cause is the
one of a notification it posts: `audio_notify_sound()` plays `AUDIO_ALERT_NOTIFICATION` once, unless the
setting `sound.alert.notifications` is off, Do Not Disturb (`notify.dnd`) is on or the app is muted, and at
most once per second for the whole system (`AUDIO_NOTIFY_GAP_MS`), so a burst is one sound. **Tested in
QEMU.**

The shell is the one other way in: `beep alarm loop` starts a looping alarm and prints the `beep stop
<handle>` that ends it (for trying and testing the kernel calls). The tone outlives the command; if the handle
is lost it sounds until the system restarts, and four such loops take all the tone voices. Whoever has a shell
can therefore do this.

`audio_alert_start(id, loop)` returns a handle; `audio_alert_stop(handle)` ends a looping tone at once,
without the 5 ms fade, so a stop in the middle of a note may click. A handle of a
tone that has finished stops nothing, also when its voice is in use again. `audio_beep(hz, ms)` plays one
note (20 to 20000 Hz, up to 10 s). Tones are kernel calls, so they work with no app running and when the
session is locked.

## Outputs

A sound device may have several outputs (rear jack, front headphone jack, built-in speaker, a monitor) of which
**one plays at a time**. The driver lists them with what is plugged in (`snddev_ops.ports`) and switches between them
(`snddev_ops.route`); a driver without the two has one output. The audio task looks every 500 ms and applies the
rule of `audio/route.c`, in this order:

1. headphones that have just been plugged in;
2. the saved choice (`sound.output.device`) when it has just been changed or plugged in;
3. the output in use, while it stays plugged in;
4. the saved choice; else headphones, speakers, a monitor.

```mermaid
stateDiagram-v2
    [*] --> Saved: first look (saved choice, else headphones, speakers, monitor)
    Saved --> Headphones: plugged in
    Headphones --> Saved: unplugged
    Saved --> Chosen: audio_port_select()
    Headphones --> Chosen: audio_port_select()
    Chosen --> Saved: its device unplugged
```

**A monitor's stream stays on.** A monitor takes a moment to lock to sound that starts, long enough to lose a short
beep whole. While a monitor is the output in use the driver asks the audio task to keep playback started
(`snddev.keep`), which sends silence between sounds. It adds no latency; the cost is that the audio task goes on
looking at the stream (every 5 ms) while the machine is silent. The first sound right after the monitor is chosen
can still be cut.

`audio_ports()` returns the list as of the last look and never waits for the hardware; `audio_port_select()` saves
the choice. `/proc/audio` has a line per output: `port <id> <kind> <place> <plugged|empty> [current] [monitor's
name]`. **Planned:** the same through `/dev/mixer` for programs, and the controls on the bar and in System Settings.

## The sound control

A build with `AUDIO=1` has a speaker on the bar, left of the clock (`gui/sound.c`). Its filled icon shows the volume
(no wave at 0 %, one up to 50 %, two above), a cross while muted, and is struck, in the error text colour, with no
output. While the popup is open the cell keeps the hover fill, not the accent. A wheel over it changes the volume by 5,
as do the volume keys; the mute key mutes. A click opens a popup, 272 wide, its right edge on the speaker's:

```
+------------------------------------+
| (>) =========o------------     60% |   mute button, volume
|------------------------------------|
| [cover] Title           [<][>][>>] |   only while an app has published what plays; a click on the
|         Artist                     |   title brings the app forward (media-controls.md)
|------------------------------------|
| Output                             |
| [#] Speakers                       |   one row per output with something plugged in,
| [#] Headphones                   v |   the one in use marked
|------------------------------------|
| [*] Sound settings...              |
+------------------------------------+
```

The content stands 9 px from the popup's outer edge (the border and 8 px). The slider looks as in System Settings; the
percent column is 28 px, 8 px after the track. With no output the slider keeps the last volume, with its fill and knob
ring in the line colour, a line in the error text colour says "No sound output.", and only the settings row follows.

```mermaid
sequenceDiagram
    participant U as user
    participant C as display server (compositor.c, sound.c)
    participant S as settings
    participant A as audio task
    U->>C: click, drag or wheel
    C->>S: sound.output.volume, mute
    C->>A: audio_port_select() (a row of "Output")
    A->>S: sound.output.device
    A->>A: apply the settings, route the output
    C->>A: audio_ports() (the last look, never waits)
```

**System Settings, Sound** (`rust/c3apps/src/apps/prefs/sound.rs`): the panel Output (a plain list of the outputs, each
with its icon and connection; volume, mute, balance), the panel Input only where the device records (volume and a level meter that
listens only while the page is open), the panel Alerts (notification sound, alert volume) and the button "Test
sound". The three sliders have one length (136 px) with the value in a column of 48 px (`Ui::slider_row`). The page reads the outputs from `/proc/audio` and writes settings; it needs no call of its own.

## A device that stops

A sound device can stop without an error. Seen on 2026-12-25 with QEMU on a Mac: the output of an external monitor
could not start (CoreAudio's log: no timeline after 10 s, no frame), QEMU gave no buffer back, and every program
that takes its time from its stream stood at 0:00.

The audio task therefore watches what the device gives back (`audio/watch.c`):

- **Stalled:** something plays and no period has come back for 500 ms (`WATCH_STALL_MS`), or the device refused to
  start. From then on the **monotonic clock** sets the pace: the task mixes 48 000 frames a second (waking every
  10 ms) and drops them, giving one to the device whenever it has room. Positions, blocking writes, `SYNC`, tones and
  the monitor source go on. Nothing is caught up and no position jumps.
- **Back:** 20 periods (`WATCH_BACK_PERIODS`) returned, none 500 ms after the one before, make the device set the
  pace again. Fewer may only be a restarted device filling a buffer of its own.
- **Restart:** a stalled device is stopped and started again after 5 s, then after twice as long each time, at most
  once a minute, and only while something plays. Rare on purpose: a start on a broken host output can hold the
  machine for seconds.
- **Kept while idle:** the state stays when the last stream closes, so the next sound goes on the clock at once, and
  it says how things were the last time something played.
- **No sound device:** a built-in stand-in (`driver` "none") takes nothing, so the same path serves a machine
  without one. Opening `/dev/dsp` succeeds there; only recording from the device's input is `ENODEV`.

The state is `output none|ok|stalled` in `/proc/audio`, `C3_DSP_GETOUTPUT` on an open `/dev/dsp` (opens no stream),
`C3_MIXER_READ_OUTPUT` on `/dev/mixer`, and in Rust `Player::sink`, `output::Output::sink` and `c3audio::sink()`.
The kernel says once on the console when it changes. `sndfault on` (root; a test switch, in `TESTS=1` builds only) makes the layer behave as
if the device gave nothing back.

A player's bar shows this state on its volume controls, which are off meanwhile ([design-system.md](../ui/design-system.md));
playing goes on.

A **restricted player** ([sandbox-design.md](../security/sandbox-design.md#restricted-processes)) may ask `C3_DSP_GETOUTPUT`
on its playback stream; the answer is that one word and tells nothing about other streams or apps.

## Kernel interface (`sdk/include/audio.h`)

| Call | Meaning |
|---|---|
| `audio_init()` | look for a sound device; called once by `init` (only in a build with `AUDIO=1`) |
| `audio_play_open(fmt, ring_bytes)` | open a playback stream; handle or `AUDIO_E_*` |
| `audio_capture_open(fmt, source, ring_bytes)` | open a capture stream |
| `audio_write(h, data, bytes)` | write whole frames, waiting while the ring is full; returns the bytes written |
| `audio_read(h, data, bytes)` | read what is there, waiting up to 1 s for the first frame |
| `audio_set_gain(h, percent)` | gain of one playback stream |
| `audio_close(h, drain)` | close; with `drain` a playback stream first plays what was written (the call does not wait) |
| `audio_close_owner(task, capture_only)` | close the streams of a task, or only its microphone streams (permission withdrawn) |
| `audio_proc(buf, max)` | the text of `/proc/audio` |
| `audio_play_open_fd`, `audio_release`, `audio_write_now`, `audio_pause`, `audio_flush`, `audio_stream_info` | for the device files: a stream owned by a descriptor (any task may use it; the close never waits), pause, flush, position. **Never run.** |
| `audio_dev_open(p, path, flags)` | called by the open system call for `/dev/dsp` and `/dev/mixer` |
| `audio_alert_start`, `audio_alert_stop`, `audio_beep` | alert tones, see above |
| `audio_mic_active()`, `audio_mic_owners(owners, max)` | is the microphone in use, and by which tasks |

Errors: `AUDIO_E_INVAL` (-1), `AUDIO_E_BUSY` (-2), `AUDIO_E_NODEV` (-3), `AUDIO_E_NOMEM` (-4).

A stream belongs to the task that opened it (for a thread: its app); other tasks cannot use the handle.
**A task that ends without closing** (it was killed, it faulted, Ctrl-C): the `audio` task compares every
stream's owner with `task_alive()` on each round and closes the streams of tasks that are gone, at the
latest 100 ms later. No hook in the scheduler is needed, and the idle task never has to take the audio lock.

Master volume, mute, balance, input volume and alert volume are not calls: they are system settings (below),
which the `audio` task reads whenever `settings_version()` changes.

Locking: one recursive mutex guards the mixer and the driver ops. It is held for one period of mixing, or
for one short device command; never while a task waits for room or for frames.

## Device files

`audio/dev_dsp.c` (kernel side) and `audio/dsp_core.c` (the part without kernel dependencies, tested on the
host). **Tested in QEMU from a user process** (`dsptest`). The open system call
(`proc/syscall.c`) asks `audio_dev_open()` first, in a build with `AUDIO=1` only.

Apps reach sound through files with the OSS interface, because it is small, well known and enough. The
request numbers and structures are those of the published OSS programming interface.

| File | State | Use |
|---|---|---|
| `/dev/dsp` opened for writing | tested in QEMU | one playback stream per open |
| `/dev/dsp` opened for reading (or both) | tested in QEMU with the test source; reading and writing on one descriptor: never run | one capture stream per open: recording. Needs the microphone permission (below) |
| `/dev/dsp-monitor`, read only | tested in QEMU | a capture stream of the final mix: **system apps only** (`EACCES` for everyone else, and for writing) |
| `/dev/mixer` | tested in QEMU | the master controls; `ioctl` only |

Recording through `/dev/dsp`: always 48 kHz (`SNDCTL_DSP_SPEED` answers 48000), 1 or 2 channels
(`SNDCTL_DSP_CHANNELS` before the first read), the input volume from `sound.input.volume`. A read waits for
the first frame (up to 5 s, then `EIO`), or with `O_NONBLOCK` returns `EAGAIN`; a read of fewer bytes than a
frame is served from a frame kept for the next read. `SNDCTL_DSP_GETISPACE` (`0x8010500D`) tells the bytes
waiting. The source is the device's input, or the kernel's 440 Hz test tone when the setting
`sound.input.device` is `test` (for tests; the permission is needed all the same).

### The /dev/dsp contract (agreed with the Music app)

- **Format first, then data.** Rate (`SNDCTL_DSP_SPEED`, 8000 to 48000) and channels (`SNDCTL_DSP_CHANNELS`
  or `SNDCTL_DSP_STEREO`) are set before the first write. Defaults: 48000 Hz, stereo. Samples are always
  signed 16-bit little-endian (`AFMT_S16_LE`). Each of these requests writes back the value in effect.
- **A format change only after a reset.** The stream is opened at the first write (or the first request that
  needs it). After that, format requests only report, except between `SNDCTL_DSP_RESET` and the next write: then
  `SPEED`, `CHANNELS` and `STEREO` are taken. The descriptor gives its stream back (the reset's fade plays out)
  and opens one of the new format when it next needs it, so the count of frames played starts at 0 again; volume,
  pause and buffer size stay. A player can so open the device before it gives up the right to open files, choose
  the format later, and change rate without opening it again. With every stream in use, the next write can fail
  with `EBUSY` for the few ms until the old stream is gone.
- **close() lets the buffer play out.** The stream keeps its slot until then. A process that is killed is
  cleaned up the same way: the close never waits (`audio_release()`), the audio task does the work.
- **Buffer size on request.** `SNDCTL_DSP_SETFRAGMENT` asks for `count x size` bytes, before the first write.
  A stream gets 16 KB by default and at most 128 KB (`AUDIO_RING_MAX`), in whole 4 KB, and never more than
  what is left of 384 KB for all streams together (`AUDIO_RING_TOTAL`); when not even 16 KB is left, the
  open fails with `ENOMEM`. **What was granted is read with `SNDCTL_DSP_GETOSPACE`** (`fragstotal x fragsize`).
- **Writes** take any number of bytes: a frame cut in two by a write is joined with the next write. A
  blocking write waits for room. With `O_NONBLOCK` (at open or by `fcntl`) it takes what fits and returns
  `EAGAIN` when nothing does. A write to a paused stream with a full buffer returns `EAGAIN` as well.
- **Position.** `SNDCTL_DSP_GETODELAY`: bytes written that have not been heard yet. `SNDCTL_DSP_GETOPTR`:
  bytes played. `C3_DSP_GETPOS` (MeoOS): frames played, frames queued, the delay to the loudspeaker in
  frames, and the monotonic clock in microseconds, all **read at the same moment**, for lip sync and progress
  bars.
- **Pause keeps the buffer.** `SNDCTL_DSP_SETTRIGGER` with `PCM_ENABLE_OUTPUT` cleared pauses (5 ms fade out),
  set resumes (5 ms fade in). Nothing is lost and no underrun is counted.
- **Reset does not click.** `SNDCTL_DSP_RESET` (a seek, a stop) fades the sound out over 5 ms and drops what
  was buffered; what is written next fades in.
- **`SNDCTL_DSP_SYNC`** waits until everything written was played (at most 10 s; returns at once when paused).
- **Volume per stream**, separate from the master: `SNDCTL_DSP_SETPLAYVOL` / `GETPLAYVOL`, 0 to 100 (the
  louder of the two halves of `left | right << 8`). It multiplies with the master volume.
- Also answered: `SNDCTL_DSP_GETFMTS`, `SETFMT`, `GETBLKSIZE`, `GETCAPS` (`DSP_CAP_TRIGGER`), `GETTRIGGER`,
  `POST` (nothing to do). Everything else: `ENOTTY`.

| Request | Number |
|---|---|
| `SNDCTL_DSP_RESET`, `SYNC`, `POST` | `0x5000`, `0x5001`, `0x5008` |
| `SNDCTL_DSP_SPEED`, `STEREO`, `GETBLKSIZE`, `SETFMT`, `CHANNELS` | `0xC0045002` to `0xC0045006` |
| `SNDCTL_DSP_SETFRAGMENT`, `GETFMTS`, `GETOSPACE`, `GETCAPS` | `0xC004500A`, `0x8004500B`, `0x8010500C`, `0x8004500F` |
| `SNDCTL_DSP_GETTRIGGER`, `SETTRIGGER` | `0x80045010`, `0x40045010` |
| `SNDCTL_DSP_GETOPTR`, `GETODELAY` | `0x800C5012`, `0x80045017` |
| `SNDCTL_DSP_GETPLAYVOL`, `SETPLAYVOL` | `0x80045018`, `0xC0045018` |
| `C3_DSP_GETPOS` (`struct c3_dsp_pos`: u64 played, u64 time_us, u32 queued, u32 delay) | `0x80185080` |

### /dev/mixer

| Request | Number | Meaning |
|---|---|---|
| `SOUND_MIXER_READ_VOLUME` / `WRITE_VOLUME` | `0x80044D00` / `0xC0044D00` | `sound.output.volume` as `left \| right << 8` |
| `SOUND_MIXER_READ_MIC` / `WRITE_MIC` | `0x80044D07` / `0xC0044D07` | `sound.input.volume` |
| `SOUND_MIXER_READ_DEVMASK` | `0x80044DFE` | bits 0 and 7 |
| `C3_MIXER_READ_MUTE` / `WRITE_MUTE` | `0x80044D80` / `0xC0044D80` | `sound.output.mute`, 0 or 1 |
| `C3_MIXER_READ_OUTPUT` | `0x80044D81` | where the sound goes: 0 no device, 1 the device takes it, 2 stalled ("A device that stops"). `C3_DSP_GETOUTPUT` (`0x80045081`) is the same on an open `/dev/dsp` |

Reading needs no right. **Writing changes a system setting** and needs the same right as the settings system
call: `perm_check(p, PERM_SETTINGS_WRITE)` unless the process is a system app.

### What is missing, and who owns it

- **No `poll`.** The process layer on this base has no `poll`, `ppoll` or `epoll` call, so a program cannot
  wait for room in the buffer together with other events; it uses a blocking write, or `O_NONBLOCK` with
  `SNDCTL_DSP_GETOSPACE`.
- **The open hook is a special case** in `sys_openat` (three lines behind `#ifdef CONFIG_AUDIO`), because
  the base has no table of device files that open as objects. `/dev/dsp`, `/dev/dsp-monitor` and
  `/dev/mixer` therefore do not show in `ls /dev`.
- `sdk/include/c3os_syscall.h` has no `C3_ENODEV`; `dev_dsp.c` defines Linux's number (19) itself.
- The Rust crate for apps is `rust/c3audio` (`Player`, `Recorder`, the master volume and mute; `c3apps` shows it
  as `c3apps::audio`). `output::Output` on top of `Player` is what a player of files or films feeds: `write` and
  `silence` never wait, `clock` gives the frames heard since the last `flush` with the time of that reading,
  `underruns` counts the gaps, `finish` and `done` play out the end. `output::SoundDevice::open` opens the device
  before the format is known, `Output::with_device` gives it one, and `into_device` takes the device back for
  another format. `done` waits for the system to take everything, which it does also when nothing is heard. Its arithmetic is tested on the host with a
  stand-in device (`tools/audio-test.sh`).
  It sits in the app crate; an SDK crate, when this base gets one, re-exports it. Tested on the host against
  a stand-in for the device files; never run on MeoOS.

### Planned interfaces of the process layer that this will move to

Agreed with the process layer's owner; **no code exists yet**, so the `#ifdef` hook in `sys_openat` and the
local `ENODEV` stay until it does.

- **`include/devfile.h`: a table of device files.** `devfile_register(name, ops, ctx, perm)` makes `/dev/<name>`
  a file that opens as an object. The open op is
  `int (*open)(void *ctx, const struct proc *p, int flags, void **obj)`, returning 0 or a negative errno and
  the object for the descriptor. Sound will register `dsp`, `dsp-monitor` and `mixer` with `perm` 0 and keep
  its own checks inside `open` (the microphone only for reading, system apps only for the monitor), because
  whether a permission is needed depends on the flags. `audio_dev_open()` becomes those three open ops and
  the hook in `sys_openat` goes; the files then show in `ls /dev`.
- **`poll` in `struct fdops`:** `unsigned (*poll)(void *obj)` returns the ready mask (readable, writable,
  error) **without sleeping and without taking a driver's lock**, plus `poll_notify(obj)` to wake waiters.
  For sound that means:
  - the audio task calls `poll_notify()` for every descriptor's stream after each period (room appeared in
    a playback ring, frames arrived in a capture ring) and when a recorder is revoked;
  - the poll op must not take the audio lock, so **the fill counters of a ring have to be readable without
    it**. Today `mix_ring.count` is only changed under the audio lock and is one 32-bit word, written in
    one store; the poll op will read that word (and the ring's size, which never changes while the stream
    is open) directly. Writable: at least one frame of room, and not paused with a full ring. Readable: at
    least one frame waiting, or revoked (so the reader wakes up and gets `EACCES`).
  - a descriptor object will keep a pointer to its stream's ring for this; the stream slot cannot be reused
    before the descriptor is closed, so the pointer stays valid for the object's life.

## Settings

In the existing registry ([settings.md](settings.md)); the keys exist only in a build with `AUDIO=1`. The
`audio` task applies them when `settings_version()` changes.

The task takes a first look as soon as a device is registered, so the outputs and the saved volume are there from the
start.

The output volume and mute are one setting each for the whole machine. The menu bar's popup, the wheel over the
speaker, the volume keys, the Sound page, `volume` and the OSS mixer all write them, so the last value chosen by any
of these is saved ([settings.md](settings.md)) and used again after a restart. The output volume is 30 only while
none has been saved (a new disk, or after a reset of the settings).

Every place that shows the output volume reads these two settings, the same ones the mixer applies, so they stay in
step while open: the bar and its popup redraw when a setting changes, and the Sound page reads them every 500 ms.
Choosing a level on the popup, the wheel, the volume keys or the Sound page ends a mute; `volume <n>` and the OSS
mixer change the level and leave the mute as it is. The sliders in Music and Video are not this volume: each sets the
level of the app's own stream, which the system volume then multiplies.

| Key | Range | Default | State |
|---|---|---|---|
| `sound.output.volume` | 0-100 | 30 | written |
| `sound.output.mute` | bool | off | written |
| `sound.output.balance` | -50..50 | 0 | written |
| `sound.input.volume` | 0-100 | 80 | written |
| `sound.alert.volume` | 0-100 | 70 | tested in QEMU |
| `sound.input.device` | `auto`, `test` | `auto` | written: `test` makes `/dev/dsp` record the kernel's 440 Hz tone |
| `sound.output.device` | `auto`, `speakers`, `headphones`, `monitor` | `auto` | the chosen [output](#outputs) |
| `sound.alert.notifications` | bool | on | tested in QEMU: a posted notification plays a sound |

## Commands and /proc/audio

An installed app that reads `/proc/audio` is told of its own recorders and streams only
([sandbox-design.md](../security/sandbox-design.md#what-an-app-sees-of-other-processes)).

Only in a build with `AUDIO=1` (`audio/cmd_audio.c`). Each is an `APP()`: a task of its own.

| Command | Meaning |
|---|---|
| `beep [<hz> [<ms>]]` | one tone, default 440 Hz for 200 ms; returns at once |
| `beep notification` / `alarm` / `error` | an alert tone, once |
| `beep notification` / `alarm` / `error` `loop` | the alert again and again; prints the handle |
| `beep stop <handle>` | end that loop |
| `play <file.wav>` | play a WAV file (16-bit PCM, mono or stereo, 8000 to 48000 Hz); Ctrl-C stops it |
| `play -t [<hz> [<ms> [<rate> [<channels>]]]]` | a sine sent through an ordinary stream of that rate: for tests of the whole path without a file. 0 Hz is silence: a stream that only keeps the device running |
| `sndfault on` / `off` | test switch, root only, in `TESTS=1` builds only: behave as if the device took no more samples |
| `sndfault noirq` | test switch, root only, in `TESTS=1` builds only: ignore the device's interrupts until `sndfault off` |
| `record <file.wav> [<seconds>]` | record the device's input to a WAV file (default 5 s, at most 60) and print the peak level; root only; shows as recording |
| `volume [<0-100> \| mute \| unmute]` | show or set `sound.output.volume` / `sound.output.mute` |

`/proc/audio`:

    device virtio-sound running 1 periods 812 empty 3 clipped 0
    output ok
    gain left 11796 right 11796 input 20971 alert 16056 of 32768
    recording 1 recorder(uid 1000)
    stream 0 play rate 44100 channels 1 owner 9 buffered 4096 xruns 0 frames 61200

`running` is the direction bits (1 playback, 2 capture); `empty` counts the times the audio task found
nothing queued in the device (an underrun on real hardware, normal in QEMU: see the state section). Intel HDA adds
`position <bytes> of <bytes> interrupts <n> late <n> fifo-errors <n>`: where the hardware reads in its buffer, the
interrupts that came, the times the position was read too late to be followed, and transfer errors. `xruns`
on a stream line are underruns (playback) or dropped periods (capture).

## Microphone permission and indicator

Written on top of the sandbox ([sandbox-design.md](../security/sandbox-design.md)). Tested in QEMU, except the first-use
prompt for an app with a window (the test has no display).

- **The check is the sandbox's own.** Opening `/dev/dsp` for reading calls `perm_check(p, PERM_AUDIO)`, which
  the sandbox maps to `SBX_MICROPHONE`: a system app always may; a sandboxed app must have the permission in
  its manifest and be granted it; when the user has not decided yet, the sandbox shows its first-use prompt,
  and only for a process that has a window. Refused: `EACCES`. Nothing of this is decided in `audio/`.
- **Withdrawn while recording.** The audio task compares `sbx_version()` with the value it saw last, once per
  round and on every read; when it changed, each sandboxed recorder is looked up again with `sbx_query()`
  (a table lookup, no prompt, "denied" for an app that is gone). **Grants are per user**: a recorder is
  remembered with the app id and the user of the process that opened the device, and those two are asked
  about, never the task that is running at that moment (`dsp_recheck()`, tested on the host: one user
  switching an app off stops her recording and not another user's). A recorder that lost the permission gets no more frames at once
  (`mix_revoke()`: its buffer is emptied and it stops counting as recording); its next read fails with
  `EACCES` and the stream is closed. The sandbox's change notification (`sbx_on_change`, 8 subscribers,
  never removed) is not used: the counter costs one comparison per 10 ms and takes no slot.
- **Who records** is kept in one place, `recording()` in `audio/audio.c`: every start and every end of a
  recording goes through it (open, close, process exit, permission withdrawn). `/proc/audio` shows the
  result: `recording 1 mic(uid 0)`.
- **The indicator is not ours.** `recording()` is where the shared privacy indicator of the camera work will
  be called (`include/privacy.h`; **not on this base**, so today it only keeps the list):
  `privacy_begin(kind, app_id, uid)` when a recording starts, after the permission check has passed, and
  `privacy_end(...)` when it ends for any reason. These calls never sleep, so they may be made with the
  audio lock held. The "at least 2 seconds" hold, the red cell on the bar and the lock screen are done
  there. `/dev/dsp-monitor` will report `PRIV_SCREEN` (it records what the system plays), not the
  microphone. A task without an app id passes its task name.
- **Recording continues while the screen is locked** (a decision of the owner: a recorder must not stop
  when the screen locks). The indicator on the lock screen is what keeps that honest.
- `SBX_MICROPHONE` is marked as enforced (`live = 1` in `sdk/kernel/sandbox_core.c`) only in a build with
  `AUDIO=1`, for the kernel and for the copy in the apps' C library, so Settings shows the switch exactly
  when something checks it.

## Voice Recorder

A Rust system app: id `recorder`, name "Voice Recorder", in "All apps". Record, pause, stop, play with seek,
rename, delete, list. Files are in `<home>/Recordings`, named `Recording YYYY-MM-DD HH.MM.wav`.

**WAV is the only format** (a decision of the owner, to keep the app light): mono, 48 kHz, 16-bit PCM,
5.76 MB per minute. The app stops recording when the disk has less than 10 MB free.

### The window

The list at the left (name and length, newest first), and at the right one of three things: the recording in
progress (time, size, level history, Pause or Resume, Stop), the chosen recording (name, date and size, its
picture, the position, Play or Pause, Record), or only the Record button when there is nothing yet. A click
in the picture seeks. The status bar counts the recordings and shows the free space.

| Key or click | Does |
|---|---|
| Space | record; pause or go on while recording |
| Enter | play or pause |
| Esc | stop |
| F2, double-click | rename, in place |
| Delete, Backspace | delete, after a question that defaults to Cancel; the file goes to the Trash |
| Right-click on a recording | Rename, Show in Files, Delete |

Recording goes on while the window is minimised or covered and while the screen is locked; the microphone
sign of the top bar stays on ([privacy-indicator.md](../ui/privacy-indicator.md)). Closing the window ends the
recording and keeps the file. A second `recorder` started from a shell is a second process; from the dock or
the Start menu the open window comes back.

### Parts

| File | Does |
|---|---|
| `rust/c3apps/src/bin/recorder/window.rs` | the window, the list of the folder, rename, delete |
| `rust/c3apps/src/bin/recorder/engine.rs` | a thread that owns `/dev/dsp`: microphone to file, file to speaker; the window sends commands and reads a status |
| `rust/c3apps/src/recorder.rs` | the rules below, without files, sound or a clock; tested on the host (`tools/audio-test.sh`) |

`tools/recorder-test.py` drives the window in QEMU (virtio-sound, the kernel's test tone).

- **Names:** `Recording 2026-12-24 16.05.wav` from the local date and time; a second recording in the same
  minute gets ` (2)`, then ` (3)`.
- **The list:** every `.wav` file of the folder that parses as a playable WAV file, with its length from the
  header; newest first by the date in the name; files with other names after those, by name.
- **Rename:** spaces at the ends are dropped, `.wav` is added once; refused when empty, longer than 48
  bytes, containing a slash, a backslash or a control character, starting with a dot, or taken.
- **Delete and rename only touch plain `.wav` file names**: a name with a path in it is never acted on.
- **While recording:** append each block, write the header again every 5 s of clock time, stop when less
  than 10 MB are free (checked before appending) or at the WAV size limit; while paused nothing is appended.
- **Playing:** where to read next, how much, the progress bar (0 to 1000), seek by time or by the bar, skip
  5 s forward or back (never outside the recording), the position the listener hears, times as `m:ss`.

### WAV layout (`rust/c3apps/src/wav.rs`, exists)

44 bytes, little-endian, then the samples:

| Offset | Bytes | Content |
|---|---|---|
| 0 | 4 | `RIFF` |
| 4 | 4 | data length + 36 |
| 8 | 8 | `WAVE`, `fmt ` |
| 16 | 4 | 16 (length of the format) |
| 20 | 2 | 1 (PCM) |
| 22 | 2 | channels |
| 24 | 4 | rate |
| 28 | 4 | bytes per second |
| 32 | 2 | bytes per frame |
| 34 | 2 | 16 (bits) |
| 36 | 4 | `data` |
| 40 | 4 | data length |
| 44 | | samples, signed 16-bit, interleaved |

- **A crash leaves a playable file.** The header is written first, samples are appended, and the header is
  written again every 5 s (`SYNC_MS`) with the length so far. `wav::Recording` does the book-keeping.
- The reader (`wav::parse`) accepts PCM 16-bit, 1 or 2 channels, 8000 to 48000 Hz; skips other chunks (also
  with odd lengths); and when the header's data length is 0 or larger than the file, takes the length from
  the file. It refuses everything else with `NotWav`, `Truncated`, `Unsupported` or `Corrupt`.
- A file can hold 4 GB less 44 bytes; `Recording::room` says when it is full.

## virtio-sound driver (`drivers/vsnd.c`)

Written from the virtio specification (section "Sound Device", device id 25). Four queues: control
(commands, polled, 1 s time limit), event (underrun events are only counted), tx (playback), rx (capture).
At start-up it asks for the device's streams and uses the first output and the first input that take 48 kHz
16-bit. Start is `SET_PARAMS`, `PREPARE`, `START`; stop is `STOP`, `RELEASE`. Each period is one buffer:
4-byte header, frames, 8-byte status. The device returns a playback buffer when it has played it; that
interrupt wakes the `audio` task. A mono input is copied to both channels.

QEMU options (ARM64 run with QEMU 11.2.0; amd64 **not run**). On ARM64 they are given with the make variable `QEMU_AUDIO`, which is empty by
default (`soc/qemu-virt/soc.mk`); amd64 has no such variable yet:

    ARM64:  -audiodev wav,id=a0,path=<file>.wav -device virtio-sound-device,audiodev=a0
    amd64:  -audiodev wav,id=a0,path=<file>.wav -device virtio-sound-pci,audiodev=a0
    to hear it on a Mac:  -audiodev coreaudio,id=a0

The device has `streams=2` by default (one output, one input).

## Intel HDA (`drivers/hda*.c`)

For QEMU amd64 (`ich9-intel-hda` with `hda-duplex`), a real PC (chipset function 8086:43c8; the codec expected
there is a Realtek ALC897, not confirmed) and the MacBook Pro 13" Early 2015 (8086:9ca0, codec Cirrus Logic CS4208). An HDA sound card is a controller (PCI; it moves verbs and sample
streams) and one or more codecs (the chips with the jacks). Written from Intel's High Definition Audio
Specification. **On real hardware: playback through the built-in speakers of the MacBook Pro only; recording has
not run on any.**

```
 audio task ── include/snddev.h ── hda_stream.c ── stream descriptor ── 32 periods in memory (DMA)
              hda_capture.c ── input stream descriptor ── 32 periods in memory (DMA)
                                        |
 hda.c (probe, log) ── hda_ctl.c (reset; CORB, RIRB) ── link ── codec 0: analog jacks (plays)
                                        |                  └── display codec: HDMI, DP (beside them)
        hda_codec.c (graph, paths)  hda_out.c, hda_hdmi.c (output verbs)  hda_ring.c (positions)     <- no hardware
```

| File | What it does |
|---|---|
| `hda.c` | finds the controller, chooses the codec, writes the log |
| `hda_ctl.c` | stops and resets the controller; verbs through the CORB and RIRB rings, polled |
| `hda_stream.c` | the output stream, its interrupt (MSI, else INTx) and the `struct snddev` |
| `hda_codec.c` | reads a codec's widget graph; finds jacks and paths (analog, and digital for display codecs) |
| `hda_out.c` | chooses the outputs and sends the verbs that set them up |
| `hda_capture.c` | the input stream: starting, stopping, reading periods |
| `hda_in.c` | chooses the input and sends the verbs that set it up |
| `hda_verbs.h` | what `hda_out.c` and `hda_in.c` share: sending verbs, the CS4208's facts |
| `hda_hdmi.c` | the display codec's verbs for a monitor |
| `hda_ring.c` | where the hardware is in the cyclic buffer |
| `hda_policy.c` | which controllers are taken, when DMA may start, the quiet default volume |
| `hda_hw.h` | registers |

**Which hardware.** Three controllers, vendor, device and class all matching (`hda_policy.c`): 8086:43c8, the
chipset function of the target PC, 8086:9ca0, the MacBook Pro 2015's, and 8086:293e, QEMU's `ich9-intel-hda`, all
class 04/03. Any other Intel audio
function is named in the log and left alone, and so is a graphics card's HDMI sound function. The first codec with
an analog output plays; a display codec plays beside it only as [below](#hdmi-and-displayport); the others are logged
and left alone.

**Start-up**, in this order: `iommu_translation()` (nothing is written unless it answers `IOMMU_OFF`); bus mastering off; power state D0; memory on; registers mapped; the stop hook
(`pci_set_stop`) registered; "No Snoop" cleared in the PCIe capability where there is one; whatever the firmware
left running stopped; controller and link reset; the codecs that report in STATESTS; new ring addresses; bus
mastering on; the codecs read. Every wait is bounded. A machine with no controller, no codec that answers or no
analog output is a machine without a sound device; the log says why in one line. A codec that leaves a verb
unanswered gets no more until the next start of a stream.

**IOMMU.** The driver asks `iommu_translation()` (`include/iommu.h`) before its first write and starts nothing
unless the answer is `IOMMU_OFF`; otherwise one log line says why. On the PC the answer comes from the ACPI `DMAR`
table (`soc/qemu-pc/dmar.c`, built with `AUDIO=1` or `IGD=1`): no table means off. ARM64 has no implementation, so
there the answer is "unknown" and this driver never starts.

**Volume.** The volume is in software ([Settings](#settings)): 100 sends the mixer's samples unchanged, and the
codec's amplifiers stay at 0 dB at most.

**Outputs.** The driver's [outputs](#outputs) are the rear line-out ("speakers") and the headphone jack (the front one
first), where each has a path, a built-in speaker when there is no line-out (a laptop), and a monitor when the graphics driver
reports one. Both jacks are set up; only the one in use has its pin driver on (every jack when none is known to have
something plugged in). A jack is empty only when its pin can tell (presence detect capability, wired as a jack) and
says so; a pin that wants to be asked first gets verb `709` (payload 0) before `F09`. Setting up: the function
group and widgets to D0, connection selects, the other inputs of a mixer on the way muted, the pin's output driver
on (the headphone amplifier only on the headphone pin), EAPD only where the pin has it, the converters at 48 kHz
16-bit stereo on stream tag 1. Every amplifier is at its 0 dB step (the offset field), never above; one that says
nothing about itself stays at its lowest step, and the log says so. The amplifiers are muted before a stream starts
and before it stops; after a stop the pins are off and the converters on no stream. No configuration defaults are
written, and no vendor verbs, GPIO or processing coefficients except on the CS4208: after D0 its vendor widget
(node 0x24) gets processing on (`703` 1) and coefficients 0x33 = 0x0001 and 0x34 = 0x1C01, and GPIO 0 of the
function group becomes an output (`716`/`717` 1, `715` 0). GPIO 0 switches the speakers' amplifier, which is
outside the codec: on while the speaker pin drives, off otherwise and after a stop. The values are those of Linux
(`sound/pci/hda/patch_cirrus.c`, `cs4208_coef_init_verbs` and the MacBook `gpio0` fixup), restated.

#### Recording

One input, chosen at start from the codec that plays: the **built-in microphone**, else a microphone jack, else
line-in (`hda_in_plan()`); a controller with no input stream or a codec with no way from such a pin to an ADC
leaves the sound device without input. On the MacBook Pro 2015 this is the digital microphone on pin `1c` through
converter `09` (from the pin configurations the machine reports). Setting up: D0, connection selects, the other
inputs of a mixer muted, the pin's input driver (with a bias voltage of 80 % or else 50 % for a microphone that
offers one), every amplifier on the way at 0 dB, the converter at 48 kHz 16-bit stereo on stream tag 2. A pin
that delivers one channel is copied to both. The input amplifiers of the CS4208's pins `18`, `1b` and `1c` have
0 dB at step 2, not where their parameters say; its coefficients are sent, its GPIO is not touched (the speakers
may be playing). The input volume (`sound.input.volume`) is applied in software and only lowers, so a quiet
microphone stays quiet. The first input stream descriptor is used, with a buffer like playback's; a period is read
one period after the hardware has passed it, which adds 10 ms. Jacks are not detected: a headset plugged into a
laptop does not take over from its built-in microphone.

`record <file.wav> [<seconds>]` (root) records and prints the peak level: the first check on a new machine, also
over SSH. The boot log (`dmesg | grep hda`) lists each ADC with its connections and the path chosen.

#### HDMI and DisplayPort

A monitor gets its sound through two drivers: the graphics unit lets sound into the picture signal, and the display
codec behind the HDA controller takes the samples. Between them is the interface `include/igd_audio.h`
(`igd_audio_info()`, `igd_audio_enable()`, `igd_audio_disable()`). The graphics side exists for Intel Rocket Lake
([HDMI sound](../graphics/intel-gpu-design.md#11-hdmi-sound)); it registers with
`audio/igd_audio.c`, whose calls fail until then and after the driver was given up. An error from
the graphics side is logged once, with its number. **Without it, no verb that changes anything is sent to the display
codec.** Sound has been heard from a monitor on the tried PC (DDI B, HDMI).
against a real monitor.

**Which output.** The monitor is one of the [outputs](#outputs): when it is in use the jacks' pins are off, and when it
cannot be set up the jacks play. The same stream, stream tag 1. A controller without
a codec that has an analog output is still no sound device, monitor or not.

**At the start of a stream**, after the jacks are set up: `igd_audio_info()`; `igd_audio_enable(48000)`; the first
digital pin, in node order (Intel's codec: the pin of the monitor's port, below), whose pin sense reports a monitor (asked for up to 100 ms) and whose ELD (the codec's
own, else the graphics driver's) lists 48 kHz 16-bit stereo PCM. Then the codec, with these verbs and no others:

| Node | Verb | Payload |
|---|---|---|
| vendor node `02`, codec 8086:2816 only | `F81` read, `781` write | the value read, with bit 0 set (first of all) |
| function group, converter, pin | `705` power state (the last two where they have one) | D0 |
| pin | `701` connection select (only with more than one connection) | the converter's entry |
| converter | `72D` channel count | 1 (two channels) |
| converter | `2` format | `0011` (48 kHz, 16-bit, stereo) |
| converter | `706` stream | `10` (tag 1, channel 0) |
| converter | `70D` digital converter | `01` (on) |
| pin | `3` output amplifier (where it has one) | 0 dB |
| pin | `707` pin control | `40` (output) |
| pin | `734` channel slot, eight times | `00`, `11`, then `F2` to `F7` (unused) |
| pin | `730`, `731`, `730`, `732` InfoFrame | index 0; the audio InfoFrame for two channels; index 0; `C0` (send) |

**At the stop**, after the stream has stopped: `732` 0, `706` 0, `70D` 0, the amplifier muted, `707` 0, and then
`igd_audio_disable()`. The same if a verb is not answered during the setup. No other vendor verb.

**When the graphics unit is asked.** Every half second only `igd_audio_connected()` (two register reads);
`igd_audio_info()` at the first look and when that answer changes ("not known" is no change), outside the audio
layer's lock. A monitor that is plugged in and does not answer is asked again at every look for 70 s (the graphics
driver sends to it only after 2, 3, 5, 10, 20 and 20 s); the marker file below stays on the disk for that time.

**The switch against a hang.** (Restarting or shutting down removes the file, unless a call into the graphics
driver has not come back.) The file is also on the disk around every read of the monitor. The setting `sound.output.hdmi` (on unless saved otherwise) is read before the first
call into the graphics driver: off, nothing is asked. Before sound is turned on for the first time after a boot,
the driver writes `/etc/sound-hdmi.trying` and syncs it, and removes it after five seconds, or when sound is turned
off again. A boot that finds the file sets the setting to off, removes the file and logs one line. The monitor stays
in the list of outputs, without the graphics unit being asked; only choosing it by hand (the bar's popup, or System
Settings) switches it on again. A saved choice of the monitor does not.

**Intel's display codec** (8086:2816) shows one pin and one converter until a vendor verb makes all of them
visible. This is **the only vendor verb the driver sends**: `781` on node `02`, with the value `F81` returned and bit
0 set (bit 1 is left as it is). It is sent only after `igd_audio_enable()` has succeeded, before the codec is moved
to D0 at each start of a stream; then the widgets are read again. The monitor's pin is the one of the port
`igd_audio_info()` names: ports 0 to 8 are pins `04`, `06`, `08`, `0a`, `0b`, `0c`, `0d`, `0e`, `0f`. These facts
come from the behaviour of Linux's driver for this codec; on the PC a monitor on port 1 has played.

**Playback.** A cyclic buffer of 32 periods (320 ms, 61 440 bytes) with one buffer descriptor each. Four periods
(40 ms) are queued. The position is read from the stream's LPIB register every 5 ms while a stream runs; the
interrupt after each period only wakes the audio task sooner, and the driver works when it never comes. A period
that has been played is filled with silence at once, so an underrun is heard as silence. **Limit:** if the audio
task does not run for more than 320 ms, the hardware goes round the buffer and may repeat up to 40 ms of old sound
once; `/proc/audio` counts this as `late`.

**Stopping** (power off, restart, `kexec`). The stop hook stops the streams, CORB and RIRB, turns interrupts off
and leaves the controller held in reset (`GCTL.CRST` 0), each wait bounded; it does not sleep.

**The log** of a start (`dmesg | grep hda`) holds the controller's id, version and GCAP, each codec's vendor id, each
pin's configuration default and capabilities, the chosen paths with their gains, and after the first stream how
many interrupts came. Of a display codec it adds the converters, pin sense (present, ELD valid), the ELD bytes and
the digital paths. A display codec that does not report at all probably needs the graphics unit's audio power first,
which this driver does not touch.

**What can play on the PC.** Tones, alerts, `play <file.wav>`, what programs write to `/dev/dsp`, and the Music app
([music.md](../apps/music.md): MP3, FLAC, Ogg Vorbis, Opus, WAV). The Video app plays on amd64 too ([video.md](../apps/video.md)).

**In QEMU** (11.2, amd64 emulated on a Mac that was also running other builds and tests) a whole run of
`tools/audio-qemu-test.py` passes, but not every run. What fails is the emulation, seen with and without interrupts:

- QEMU's codec (`hw/audio/hda-codec.c`) holds 8192 bytes of its own and drops all of it when the host's sound side
  falls behind: 42.7 ms vanish from one sound, with no silence and nothing counted in the guest.
- When the emulated machine is held up, the codec takes samples in bursts, faster than real time: the queue is
  then counted `empty`, and `dsptest`'s checks of the position's rate can fail.

With `--noirq` (interrupts ignored) every run so far lost 42.7 ms in one sound and was otherwise exact, the queue
never empty; polling alone therefore plays. A real controller reads at 48 kHz and does neither of the two.

**Planned:** DisplayPort sound, jack detection for inputs, choosing an input.

QEMU:

    -audiodev wav,id=a0,path=<file>.wav -device ich9-intel-hda -device hda-duplex,audiodev=a0

`tools/audio-qemu-test.py <PC build>` uses these (`--noirq`: interrupts ignored; `--cycles`: many starts and stops).
`tools/hda-stop-test.py <PC build>` checks the IOMMU answer, the quiet first volume and the stop at power-off.

## Tests

Nothing here needs loudspeakers or a microphone.

| What | How | State |
|---|---|---|
| Mixer core: mixing and saturation, gains, mute and balance, resampler accuracy up to 15 kHz, bit-exact pass-through across ring wrap-arounds, underrun, pause, flush and position, limits and bad arguments, the three capture sources, tones, eight streams for ten seconds | `tools/audio-test.sh` (host C compiler, with sanitizers where available) | **exists**: 274 183 checks |
| Device files without the kernel: OSS request numbers, frames cut by a write or a read, the buffer grant, volume packing | the same script | **exists**: 8596 checks |
| Intel HDA without hardware: reading widgets, ranges and wide entries, pins by role, analog and digital paths, a dead end with a loop, a codec that stops answering at any verb; every verb that sets an output up, mutes it and turns it off (only allowed verbs, no gain above 0 dB); the position arithmetic | the same script | **exists** |
| WAV: header layout, reading back, unfinished recordings, other chunks, malformed files, header updates, the size limit | the same script (host `rustc --test`) | **exists**: 7 tests |
| Rust sound module against a stand-in for the device files: every call a player and a recorder make, errors that must close the descriptor, the mixer calls | the same script | **exists**: 6 tests |
| Voice Recorder logic: dates, names, the list, rename and delete rules, a 15 s session with a pause, the disk and size limits, playing and seeking | the same script | **exists**: 6 tests |
| Sound from a user process: `dsptest` (`user/tests/dsptest.c`, in an `AUDIO=1 TESTS=1` image only) exercises every request of `/dev/dsp` and `/dev/mixer`; `tools/audio-qemu-test.py` runs it, measures a tone it plays and kills one | part of the QEMU test | **exists and passes** |
| Playback in the system (virtio-sound, or Intel HDA for a PC build) | `tools/audio-qemu-test.py [build dir]`: boots QEMU with `-audiodev wav` (no network, no ports, no sound on the host), plays a beep, one resampled stream, two streams at once, a player that is killed and the alert sounds, then measures the WAV file QEMU wrote (format, length, frequency, level against the volume, gaps, the notes of each alert) and reads `/proc/audio` (underruns, streams left open) | **exists**: 130 checks |
| A device that stops, and none | `tools/audio-stall-test.py <build dir>` (an `AUDIO=1 TESTS=1` build; `-audiodev none`): the switch, the rate by the guest's clock, `dsptest` while stalled, a restart, recovery, a machine without the device, for a PC also a controller without a codec; with `TEST=1` the Music app (an MP3) | **exists** |
| Recording in the system | part of `tools/audio-qemu-test.py`: `dsptest rec` records the test tone (frames, 440 Hz, level) and the device's input; a sandboxed copy installed as `mic` is refused without the permission, records with it, and loses its stream when the permission is withdrawn while it records; the monitor is refused to it | **exists and passes**; the device's input cannot be tested with QEMU's `wav` backend |
| Intel HDA recording | `tools/audio-qemu-test.py [PC build] --input` (Linux host, QEMU's `alsa` backend): a 1000 Hz tone fed to the emulated codec is recorded by `dsptest rec` and `record`, also while a sound plays | **exists and passes**; QEMU's codec records from a line-in |
| The real microphone | by hand on the real PC (a decision of the owner); QEMU's `coreaudio` backend on macOS only plays | **Planned** |

The host tests judge with floating point; the code under test has none.

## Build order

1. virtio-sound playback in QEMU; shell commands `beep` and `play`. **Done** on ARM64, except playing a WAV
   file from the disk, which has not been tried.
2. Settings keys, the `volume` command, `/proc/audio` (streams, underruns, device counters). **Done**; the
   device key is still planned.
3. `/dev/dsp`, the Rust module, alerts for notifications. **Done** in QEMU.
4. Capture, the microphone permission, the bar cell. Capture and the permission are **done** in QEMU, except
   the device's own input; the bar cell belongs to the shared privacy indicator.
5. Volume slider on the bar, Sound page in System Settings. **Done.**
6. Voice Recorder. **Done** in QEMU.
7. Intel HDA for QEMU amd64 (`ich9-intel-hda` with `hda-duplex`) and a real PC. **Done** for playback in QEMU and on the
   MacBook Pro's speakers; the real PC has not run this code.

Later: USB audio, DisplayPort audio, volume per app.

## Open points

- **Not run yet:** the virtio-sound capture queue with data (QEMU's `wav` backend has no input), a real
  microphone, the first-use permission prompt for an app with a window, reading and writing on one
  descriptor, `play <file.wav>`, balance and input volume inside the
  system, the Rust modules in a program, and anything on amd64.
- **20 ms of queue against a real-time backend** (see "What the first runs in QEMU showed"). If a loudspeaker
  backend or real hardware shows gaps, `SNDDEV_QUEUE` goes to 3.
- **Latency, processor time and memory are not measured on MeoOS** (see "Goals" for what is known).
- **No sound device, no clock:** the monitor and test sources only run while a sound device runs. A machine
  without one cannot use them. A small timer-driven "null" device would fix this if tests need it.
- **Alarms and mute:** today mute silences every alert. An alarm clock may have to sound anyway.
- **The `audio` task is not on the list of essential tasks**; killing it stops sound until the next boot.
- **Processor time of the resampler on MeoOS** is not measured (see the host figures); eight streams that all
  need conversion may pass the 1 % goal on a slow machine. **Capture at other rates** than 48 kHz is not
  planned unless an app needs it.
- **Device choice** (`sound.output.device`) means nothing while only one device can be registered.
- `audio_init()` starts the sound drivers from a table, virtio-sound first; the first that finds its device is used.
  With `MODULES=1` they are files of their own ([driver-modules.md](../drivers/driver-modules.md)).
