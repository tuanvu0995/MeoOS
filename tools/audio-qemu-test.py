#!/usr/bin/env python3
"""Test of sound in the running system (docs/system/audio-design.md): the audio task, the mixer and the virtio-sound
driver, heard through QEMU.

usage: tools/audio-qemu-test.py [build directory] [--keep] [--log file] [--noirq] [--cycles] [--input]
       (default build directory: build-audio; needs `make AUDIO=1 TESTS=1 BUILD=<dir>` first)

The build decides the machine: an ARM64 build gets virtio-sound, a PC build (SOC=qemu-pc) Intel HDA
(ich9-intel-hda with the codec hda-duplex), which is emulated on a Mac and therefore slow. That codec records from
a line-in; the WAV backend gives it nothing to record (see --input).

--noirq   the guest ignores the sound device's interrupts (`sndfault noirq`): everything must still play,
          which shows that polling alone is enough (Intel HDA).
--cycles  only this: the device is started and stopped many times.
--input   only this: recording from the device's input (Intel HDA, Linux host with QEMU's alsa backend). A 1000 Hz
          tone is fed to the emulated codec through ALSA's "file" plugin; `dsptest rec` and the `record`
          command must hear it, also while a sound plays.

Boots the kernel in QEMU with a virtio-sound device whose sound goes to a WAV file instead of a loudspeaker
(-audiodev wav), logs in on the serial console and plays, one after the other, while a silent stream keeps
the device running (QEMU starts the WAV file anew every time the guest starts the device again):

  1. `beep 440 2000` at volume 100                       an alert tone (no stream)
  2. `play -t 1000 1500 44100 1` at volume 50            one stream, resampled from 44.1 kHz mono
  3. `dsptest two`                                       two streams at once from one process (48 kHz and 8 kHz)
  4. a `play` that is killed half way                    its stream must be closed for it
  5. `dsptest tone 880 1000 44100`                       a user process playing through /dev/dsp
  6. `dsptest`                                           the process's self-test of /dev/dsp and /dev/mixer
  7. `dsptest block`, killed                             the descriptor's stream must be closed for it
  8. recording: `dsptest rec` with the kernel's 440 Hz test tone as the input (the setting
     sound.input.device = test) and from the device's input; a sandboxed copy of dsptest installed as "mic"
     is refused without the microphone permission, records with it, and loses the stream when the
     permission is withdrawn while it records; /dev/dsp-monitor is for system apps only
  9. alert sounds: a posted notification plays one, several posted at once play one, Do Not Disturb, the
     setting sound.alert.notifications and a muted app silence it, `beep notification|alarm|error`, the level
     follows sound.alert.volume, and a looping alarm repeats until `beep stop`. Each case lies between two
     short marker beeps in the recording, so what it played (or that it played nothing) does not depend on
     how fast the host types the commands

Then it stops QEMU and measures the WAV file: format, and for each sound its length, frequency (zero
crossings and the level of the expected frequencies), peak level against the volume that was set, gaps (runs
of silence inside a sound) and, for single tones, breaks in the wave (a lost or repeated period). It also
reads /proc/audio in the guest: no stream underrun, no stream left open.

--keep  keep the WAV file (its path is printed).
--log   write everything the serial console printed to this file.

Uses no network and no ports and makes no sound on the host. The disk image and the WAV file are fresh
files in the build directory, removed at the end."""
import math
import os
import re
import signal
import struct
import subprocess
import sys
import threading
import time

argv = sys.argv[1:]


def option(name):
    """Remove "--name value" from the arguments and return the value, or None."""
    if name not in argv:
        return None
    i = argv.index(name)
    value = argv[i + 1]
    del argv[i:i + 2]
    return value


log = option("--log")
keep = "--keep" in argv
noirq = "--noirq" in argv
cycles = "--cycles" in argv
capture = "--input" in argv
args = [a for a in argv if not a.startswith("--")]
build = args[0] if args else "build-audio"
with open(os.path.join(build, "c3os.elf"), "rb") as f:
    PC = struct.unpack_from("<H", f.read(20), 18)[0] == 62      # the ELF machine: x86-64
DEVICE = "intel-hda" if PC else "virtio-sound"
TAG = "[hda]" if PC else "[vsnd]"
SLOW = 4 if PC else 1                               # the PC is emulated: longer waits for its answers

RATE = 48000
TONE_AMP = 16384                                    # MIX_TONE_AMP: peak of a generated tone
MARKER_HZ = 3000                                    # separates the alert cases in the recording
# the notes of audio/tone.c: (start in ms, length in ms, Hz)
NOTIFICATION = [(0, 80, 880), (110, 160, 1319)]
ALARM = [(0, 150, 988), (250, 150, 988), (500, 150, 988)]
ALARM_PERIOD = 1250                                 # ms: a looping alarm starts again after this
ERROR = [(0, 120, 392), (160, 220, 262)]
BOOT_BANNER = "[boot] reset reason:"                # printed once per boot: a second one is a restart
FAULT_MARKS = ("*** EXCEPTION", "task killed", "stack overflow", "has not yielded", "[crash]", "WATCHDOG")

disk = os.path.join(build, "audio-test-disk.img")
wav = os.path.join(build, "audio-test.wav")
with open(disk, "wb") as f:
    f.truncate(64 << 20)
if os.path.exists(wav):
    os.remove(wav)
audiodev = ["-audiodev", f"wav,id=a0,path={wav},out.frequency={RATE},out.channels=2,out.format=s16"]
MIC_HZ, MIC_PEAK = 1000, 8000
env = dict(os.environ)
source = os.path.join(build, "audio-test-input.raw")
asound = os.path.join(build, "audio-test-asound.conf")
if capture:
    # 60 s of stereo tone for the input; what the guest plays is thrown away
    with open(source, "wb") as f:
        f.write(b"".join(struct.pack("<hh", v, v) for v in
                         (round(MIC_PEAK * math.sin(2 * math.pi * MIC_HZ * i / RATE)) for i in range(RATE))) * 60)
    with open(asound, "w") as f:
        f.write('pcm.!default { type file; slave.pcm { type null }; file "/dev/null"; format raw; '
                f'infile "{os.path.abspath(source)}" }}\n')
    env["ALSA_CONFIG_PATH"] = os.path.abspath(asound)
    audiodev = ["-audiodev", f"alsa,id=a0,out.frequency={RATE},in.frequency={RATE},"
                             "out.try-poll=off,in.try-poll=off"]
if PC:
    sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tests", "arch"))
    import amd64                                    # noqa: E402
    command = ([amd64.QEMU] + amd64.qemu_args(os.path.join(build, amd64.KERNEL), disk, amd64.MEMORY)
               + amd64.smp_args(int(os.environ.get("QEMU_SMP", "1"))) + audiodev
               + ["-device", "ich9-intel-hda", "-device", "hda-duplex,audiodev=a0"])
else:
    command = (["qemu-system-aarch64", "-M", "virt,gic-version=2", "-cpu", "cortex-a57", "-smp",
                os.environ.get("QEMU_SMP", "2"), "-m", "128M", "-kernel", os.path.join(build, "c3os.elf"),
                "-global", "virtio-mmio.force-legacy=false", "-drive", f"file={disk},if=none,format=raw,id=hd0",
                "-device", "virtio-blk-device,drive=hd0", "-nic", "none", "-device", "virtio-rng-device"]
               + audiodev + ["-device", "virtio-sound-device,audiodev=a0"])
qemu = subprocess.Popen(command + ["-display", "none", "-serial", "stdio", "-monitor", "none"],
                        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env)
out = bytearray()


def reader():
    while True:
        data = qemu.stdout.read1(4096)
        if not data:
            break
        out.extend(data)


threading.Thread(target=reader, daemon=True).start()


def wait_for(text, seconds, start=0):
    end = time.time() + seconds
    while time.time() < end:
        if text.encode() in out[start:]:
            return True
        time.sleep(0.05)
    return False


def send(text):
    qemu.stdin.write(text.encode())
    qemu.stdin.flush()


def run(cmd, seconds=20):
    """Type a command and return what it printed up to the next prompt, and whether the prompt came back."""
    start = len(out)
    send(cmd + "\r")
    end = time.time() + seconds * SLOW
    while time.time() < end:
        text = out[start:].decode(errors="replace")
        if text.count("root@meoos") >= 1 and text.rstrip().endswith("#"):
            return text, True
        time.sleep(0.05)
    return out[start:].decode(errors="replace"), False


failed = 0


def check(name, ok, detail=""):
    global failed
    print(("ok   " if ok else "FAIL ") + name + (("\n     " + detail.strip().replace("\n", "\n     ")) if not ok and detail else ""))
    failed += 0 if ok else 1


def proc_audio():
    """/proc/audio as (device line as a dict of its numbers, list of stream lines)."""
    t, _ = run("cat /proc/audio", 10)
    device, streams = {}, []
    for line in t.splitlines():
        w = line.split()
        if w[:1] == ["device"]:
            device = {"name": w[1], **{w[i]: int(w[i + 1]) for i in range(2, len(w) - 1, 2)}}
        elif w[:1] == ["stream"]:
            streams.append(line.strip())
    return device, streams, t


# ---- measuring the recording ----

def read_wav(path):
    """(rate, channels, bits, list of left samples, list of right samples). QEMU writes the lengths in the
    header only when it exits cleanly, so the length is taken from the file."""
    with open(path, "rb") as f:
        data = f.read()
    if data[:4] != b"RIFF" or data[8:12] != b"WAVE":
        raise ValueError("not a WAV file")
    fmt, channels, rate, _, _, bits = struct.unpack_from("<HHIIHH", data, 20)
    at = data.index(b"data", 12) + 8
    n = (len(data) - at) // 2
    samples = struct.unpack_from(f"<{n}h", data, at)
    if fmt != 1 or channels != 2:
        return rate, channels, bits, list(samples), []
    return rate, channels, bits, list(samples[0::2]), list(samples[1::2])


def sounds(x, gap_ms=15, floor=8):
    """Split into sounds: (first, last + 1) of every stretch that has no silence longer than gap_ms."""
    gap = RATE * gap_ms // 1000
    found, start, last = [], None, None
    for i, v in enumerate(x):
        if abs(v) <= floor:
            continue
        if start is not None and i - last > gap:
            found.append((start, last + 1))
            start = None
        if start is None:
            start = i
        last = i
    if start is not None:
        found.append((start, last + 1))
    return found


def level(x, hz):
    """Amplitude of the component of x at hz (Goertzel)."""
    w = 2 * math.pi * hz / RATE
    c = 2 * math.cos(w)
    s1 = s2 = 0.0
    for v in x:
        s1, s2 = v + c * s1 - s2, s1
    power = s1 * s1 + s2 * s2 - c * s1 * s2
    return 2 * math.sqrt(max(power, 0.0)) / len(x)


def crossings_hz(x):
    """Frequency from the upward zero crossings (meaningful for a single tone)."""
    ups = [i for i in range(1, len(x)) if x[i - 1] < 0 <= x[i]]
    return (len(ups) - 1) * RATE / (ups[-1] - ups[0]) if len(ups) > 1 else 0.0


def longest_silence(x, floor=8):
    """Longest run of samples at or near zero, in samples. A sine crosses zero in one or two samples."""
    best = run_len = 0
    for v in x:
        run_len = run_len + 1 if abs(v) <= floor else 0
        best = max(best, run_len)
    return best


def worst_break(x, hz):
    """Largest deviation from a pure sine of hz: |x[n] - 2cos(w)x[n-1] + x[n-2]|, which is 0 for a perfect
    sine and of the order of the amplitude where a piece of the wave is missing or repeated."""
    c = 2 * math.cos(2 * math.pi * hz / RATE)
    return max(abs(x[i] - c * x[i - 1] + x[i - 2]) for i in range(2, len(x)))


def job(text):
    """The task number the shell prints for a background command: "[15]"."""
    for line in text.splitlines():
        line = line.strip()
        if line.startswith("[") and line.endswith("]") and line[1:-1].isdigit():
            return line[1:-1]
    return None


def gain(percent):
    return (percent / 100) ** 2                     # the mixer's square law


cases = []
looped = 0.0
try:
    check("boot", wait_for("login:", 30 * SLOW), out.decode(errors="replace")[-400:])
    check("the sound device was found", f"[audio] {DEVICE}".encode() in out, out.decode(errors="replace")[-2000:])
    if PC:
        for line in out.decode(errors="replace").splitlines():
            if TAG in line:
                print("     " + line.strip())
    send("root\r")
    check("login", wait_for("root@meoos", 10 * SLOW))
    time.sleep(0.5)

    dev, streams, t = proc_audio()
    check("/proc/audio: device stopped, nothing open", dev.get("name") == DEVICE and dev.get("running") == 0
          and not streams, t)
    if noirq:
        t, back = run("sndfault noirq")
        check("interrupts ignored from here on", back and "sndfault:" not in t, t)
    if cycles:
        CYCLES = 30
        for i in range(CYCLES):                     # each beep ends before the next: the device stops in between
            run(f"beep {400 + 20 * i} 40")
            time.sleep(0.4)
        time.sleep(1.0)
        dev, streams, t = proc_audio()
        print(f"     after {CYCLES} starts and stops: " + " / ".join(x.strip() for x in t.splitlines() if x.strip()
                                                                  .startswith(("device", "output", "position"))))
        check("started and stopped many times: the device is stopped and takes sound",
              dev.get("running") == 0 and "output ok" in t and dev.get("periods", 0) >= CYCLES * 4, t)
        t, back = run("echo still-$((40 + 2))", 10)
        text = out.decode(errors="replace")
        check("the shell still answers, no fault", back and "still-42" in t
              and not any(m in text for m in FAULT_MARKS), text[-600:])
        print(f"{failed} failed")
        if os.path.exists(wav):
            os.remove(wav)
        sys.exit(1 if failed else 0)                # "finally" below stops QEMU and removes the disk

    if capture:
        def heard(name):
            t, _ = run("dsptest rec 1000", 30)
            m = re.search(r"rec: (\d+) frames, ([\d.]+) Hz, peak (\d+)", t)
            print("     " + (m.group(0) if m else t.strip()))
            check(name, bool(m) and int(m.group(1)) == RATE and abs(float(m.group(2)) - MIC_HZ) <= 2
                  and abs(int(m.group(3)) - MIC_PEAK) <= MIC_PEAK // 10, t)

        run("settings set sound.input.volume 100")
        heard("the input is recorded: the tone, at its level")
        heard("a second recording, after the input was stopped")
        run("play -t 500 20000 &")
        heard("recording while a sound plays")
        t, _ = run("record /root/mic.wav 2", 30)
        m = re.search(r"record: 2000 of 2000 ms, peak (\d+) of 32767", t)
        check("record writes a file and prints the peak", bool(m) and int(m.group(1)) > MIC_PEAK // 2, t)
        t, _ = run("record /root/short.wav 5 &")
        pid = job(t)
        time.sleep(1.0)
        dev, streams, t = proc_audio()
        check("... shows as recording", "recording 1 " in t, t)
        if pid:
            run("kill " + pid)
        time.sleep(0.7)
        dev, streams, t = proc_audio()
        check("... and a killed one stops recording", "recording 0" in t and "capture" not in t.split("$ cat")[-1]
              and not any("stream" in s and "capture" in s for s in streams), t)
        text = out.decode(errors="replace")
        check("no fault on the console", not any(m in text for m in FAULT_MARKS), text[-600:])
        print("FAILED" if failed else "all checks passed")
        for path in (source, asound):
            os.remove(path)
        sys.exit(1 if failed else 0)

    # a silent stream for the whole test: the device stays running, so QEMU writes one continuous file
    t, _ = run("play -t 0 60000 &")
    holder, held_at = job(t), time.time()

    def hold():
        """Replace the silent stream before its 60 s are over (the new one first: the device must not stop)."""
        global holder, held_at
        t, _ = run("play -t 0 60000 &")
        new = job(t)
        # the old stream may only go when the new one is open, which takes a moment on a busy host
        end = time.time() + 5
        while True:
            _, streams, t = proc_audio()
            if len(streams) >= 2 or time.time() > end:
                break
            time.sleep(0.2)
        check("a new silent stream takes over", new is not None and len(streams) >= 2, t)
        if holder:
            run("kill " + holder)
        holder, held_at = new, time.time()

    check("a silent stream keeps the device running", holder is not None, t)
    time.sleep(0.5)

    # 1. an alert tone at full volume
    run("volume 100")
    t, back = run("beep 440 2000")
    check("beep 440 2000", back and "beep:" not in t, t)
    time.sleep(2.6)

    # 2. one stream at 44.1 kHz mono, volume 50
    t, _ = run("volume 50")
    check("volume 50", "volume 50" in t, t)
    t, back = run("play -t 1000 1500 44100 1", 15)
    check("play -t 1000 1500 44100 1", back and "play:" not in t, t)
    time.sleep(0.6)

    # 3. two streams at once: 48 kHz and 8 kHz
    # one process opens both, so they start together: two commands typed one after the other start as far
    # apart as the host is slow (60 to 160 ms on a busy machine), and the two sounds would not lie on each other
    t, back = run("dsptest two", 15)
    check("two streams at once", back and "dsptest:" not in t, t)
    time.sleep(1.6)                                 # the 8 kHz stream buffers one second

    # 4. a player that is killed: the audio task must close its stream
    t, _ = run("play -t 700 30000 &")
    pid = job(t)
    time.sleep(1.0)
    dev, streams, t = proc_audio()
    check("both open streams show in /proc/audio, without underrun", len(streams) == 2
          and all("xruns 0 " in s for s in streams), t)
    check("the player has a task number", pid is not None, t)
    if pid:
        run("kill " + pid)
        time.sleep(1.0)
        dev, streams, t = proc_audio()
        check("the stream of the killed player was closed", len(streams) == 1, t)
    # 5. to 7. the same through file descriptors, from a user process (user/apps/dsptest.c)
    time.sleep(0.5)
    t, back = run("dsptest tone 880 1000 44100", 15)
    check("a process plays through /dev/dsp", back and "dsptest:" not in t, t)
    time.sleep(1.0)
    t, back = run("dsptest", 60)
    check("dsptest: every request of /dev/dsp and /dev/mixer", back and "all passed" in t and "FAIL" not in t, t)
    for line in t.splitlines():
        if "FAIL" in line or line.startswith("dsptest:") or "frames in" in line:
            print("     " + line.strip())
    t, _ = run("dsptest block &")
    pid = job(t)
    time.sleep(0.7)
    dev, streams, t = proc_audio()
    check("a process's stream shows in /proc/audio", pid is not None and len(streams) == 2, t)
    if pid:
        run("kill " + pid)
        time.sleep(0.7)
        dev, streams, t = proc_audio()
        check("the stream of the killed process was closed", len(streams) == 1, t)
    # 8. recording
    def rec(cmd, seconds=20):
        """Run a dsptest rec command: (frames, Hz, peak) or None, and the text."""
        t, _ = run(cmd, seconds)
        m = re.search(r"rec: (\d+) frames, ([\d.]+) Hz, peak (\d+), ispace ok", t)
        return ((int(m.group(1)), float(m.group(2)), int(m.group(3))) if m else None), t

    hold()
    run("settings set sound.input.device test")
    got, t = rec("dsptest rec 1000")
    check("a system app records the test tone", got is not None, t)
    if got:
        print(f"     recorded {got[0]} frames, {got[1]:.2f} Hz, peak {got[2]}")
        check("recording: one second, 440 Hz, at the test tone's level", got[0] == 48000 and abs(got[1] - 440) <= 0.5
              and abs(got[2] - TONE_AMP) <= 2, str(got))
    t, back = run("sandbox install dsptest mic Mic Test")
    check("install a sandboxed copy of dsptest as \"mic\"", back and "sandbox:" not in t, t)
    t, _ = run("mic rec 200")
    check("without the microphone permission the open is refused (EACCES)", "rec: open failed (-13)" in t, t)
    # the app has no window and the user has not decided: the sandbox must refuse without asking anybody
    ps, _ = run("ps")
    check("... and no prompt appears for a process without a window (no permd started)", "permd" not in ps.split("ps", 1)[-1], ps)
    t, _ = run("sandbox list")
    check("... and the question stays open (microphone=ask)", re.search(r"^mic .*microphone=ask", t, re.M) is not None, t)
    t, _ = run("mic monitor")
    check("the monitor is refused to an app that is not a system app", "monitor: open failed (-13)" in t, t)
    t, _ = run("dsptest monitor")
    check("a system app reads the monitor; nobody opens it for writing", "monitor: open ok, read 19200 bytes" in t
          and "open for writing refused" in t, t)
    t, back = run("sandbox allow mic microphone")
    check("grant the microphone", back and "sandbox:" not in t, t)
    got, t = rec("mic rec 500")
    check("with the permission the sandboxed app records", got is not None and got[0] == 24000 and abs(got[1] - 440) <= 1, t)
    start = len(out)
    run("mic rec-wait &")
    time.sleep(1.0)
    dev, streams, t = proc_audio()
    check("/proc/audio names who records", "recording 1 mic(uid 0)" in t, t)
    # typed without waiting for the prompt: the command also saves the grants to the disk before it returns,
    # which is not part of what is measured
    denied_at = time.time()
    send("sandbox deny mic microphone\r")
    failed_read = wait_for("rec-wait: read failed (-13)", 5, start)
    took = time.time() - denied_at
    run("true")                                     # let the command finish and the prompt come back
    check("permission withdrawn while recording: the read fails with EACCES", failed_read, out[start:].decode(errors="replace"))
    print(f"     the recorder was stopped {took:.2f} s after the command was typed")
    check("... at once: within a second", failed_read and took < 1.0, f"{took:.2f} s")
    time.sleep(0.5)
    dev, streams, t = proc_audio()
    check("... and nobody records any more, the stream is closed", "recording 0" in t and len(streams) == 1, t)
    run("sandbox forget mic")
    # the device's own input: QEMU's wav backend has nothing to record, but the periods must arrive
    run("settings set sound.input.device auto")
    got, t = rec("dsptest rec 300", 30)
    if "Can not open `virtio-sound.in'" in out.decode(errors="replace") \
            or "Could not create a backend for voice `adc'" in out.decode(errors="replace"):
        # QEMU's wav backend only plays: it has no input, so the device never fills a capture buffer. The
        # read must then end with an error instead of hanging; recording itself is covered by the test tone.
        print("     QEMU's wav backend has no input: the device's capture queue cannot be tested here")
        check("no input on the host: the read ends with an error instead of hanging", "rec: read failed (-5) after 0 frames" in t, t)
    else:
        check("the device's input delivers frames (the driver's capture queue)", got is not None and got[0] == 14400, t)
        if got:
            print(f"     device input: {got[0]} frames, peak {got[2]}")

    # 9. alert sounds. cases: (name, expected notes, alert volume), in the order of the markers
    def marker():
        time.sleep(0.3)
        run(f"beep {MARKER_HZ} 100")
        time.sleep(0.5)

    def case(name, cmds, notes, volume=70, says="notify: sent", wait=1.5):
        """Run the commands between two markers; the recording is looked at after QEMU has stopped."""
        if time.time() - held_at > 30:
            hold()
        marker()
        for cmd in cmds:
            t, back = run(cmd)
            posts = len(re.findall(r"notify (?:send|as) ", cmd))
            check(f"{name}: {cmd}", back and t.count(says) >= posts and "beep:" not in t, t)
        time.sleep(wait)
        cases.append((name, notes, volume))

    hold()
    run("volume unmute")
    run("volume 100")
    case("a posted notification", ["notify send Hello World"], NOTIFICATION)
    case("four notifications at once", ["notify as b1 x; notify as b2 x; notify as b3 x; notify as b4 x"],
         NOTIFICATION)
    t, _ = run("notify list")
    check("... all four are stored", all(re.search(rf"^b{i}\s", t, re.M) for i in range(1, 5)), t)
    case("Do Not Disturb", ["settings set notify.dnd 1", "notify as c1 x"], [])
    run("settings set notify.dnd 0")
    case("sound.alert.notifications off", ["settings set sound.alert.notifications 0", "notify as c2 x"], [])
    run("settings set sound.alert.notifications 1")
    case("a muted app", ["notify mute c3", "notify as c3 x"], [], says="notify: muted")
    run("notify unmute c3")
    case("switched on again", ["notify as c4 x"], NOTIFICATION)
    case("alert volume 35", ["settings set sound.alert.volume 35", "notify as c5 x"], NOTIFICATION, 35)
    case("alert volume 100", ["settings set sound.alert.volume 100", "notify as c6 x"], NOTIFICATION, 100)
    case("alert volume 0", ["settings set sound.alert.volume 0", "notify as c7 x"], [])
    run("settings set sound.alert.volume 70")
    case("beep notification", ["beep notification"], NOTIFICATION)
    case("beep alarm (once)", ["beep alarm"], ALARM)
    case("beep error", ["beep error"], ERROR)
    hold()
    marker()
    started = time.time()
    t, back = run("beep alarm loop")
    m = re.search(r"beep stop (\d+)", t)
    check("beep alarm loop prints how to stop it", back and m is not None, t)
    time.sleep(4.5)
    if m:
        run("beep stop " + m.group(1))
    looped = time.time() - started
    time.sleep(2 * ALARM_PERIOD / 1000)             # a tone that was not stopped would be heard here
    marker()

    if holder:
        run("kill " + holder)

    time.sleep(1.0)
    dev, streams, t = proc_audio()
    check("afterwards: no stream open, device stopped", not streams and dev.get("running") == 0, t)
    check("nothing clipped", dev.get("clipped") == 0, t)
    # "empty" is not checked: QEMU takes the queued periods into a buffer of its own, often both at once,
    # so an empty queue is normal here and no gap in the sound (include/snddev.h). Gaps are measured below.
    print(f"     guest counters: {dev.get('periods')} periods played, queue found empty {dev.get('empty')} times, "
          f"{dev.get('clipped')} clipped samples")
    t, back = run("cat /proc/audio", 10)
    print("     " + " / ".join(x.strip() for x in t.splitlines() if x.strip().startswith(("device", "position"))))
    text = out.decode(errors="replace")
    complaints = [x for x in text.splitlines() if TAG in x and (not PC or re.search(
        "did not|cannot|out of memory|no sound|no interrupt", x))]
    check("no driver complaint in the kernel log", back and not complaints, "\n".join(complaints))
    for line in text.splitlines():
        if "[hda] first stream" in line or "[audio]" in line:
            print("     " + line.strip())

    t, back = run("echo still-$((40 + 2))", 10)
    check("the shell still answers", back and "still-42" in t, t)
    text = out.decode(errors="replace")
    check("no restart", text.count(BOOT_BANNER) == 1, f"{text.count(BOOT_BANNER)} boot banners\n" + text[-600:])
    marks = [m for m in FAULT_MARKS if m in text]
    check("no fault on the console", not marks, " ".join(marks) + "\n" + text[-600:])
finally:
    qemu.send_signal(signal.SIGTERM)                # a clean exit: QEMU then finishes the WAV file
    try:
        qemu.wait(10)
    except subprocess.TimeoutExpired:
        qemu.kill()
        qemu.wait()
    os.remove(disk)
    if log:
        with open(log, "wb") as f:
            f.write(out)

try:
    rate, channels, bits, left, right = read_wav(wav)
    check("recording: 48000 Hz, 2 channels, 16 bits", (rate, channels, bits) == (RATE, 2, 16), f"{rate} Hz, {channels} channels, {bits} bits")
    check("recording: left and right are the same", left == right)
    found = sounds(left)
    lengths = ", ".join(f"{(b - a) / RATE * 1000:.0f} ms" for a, b in found)
    check("recording: at least the five sounds that are measured", len(found) >= 5, f"{len(found)} sounds: {lengths}")
    # (name, expected ms, tones as (hz, peak), tolerance of the length in ms)
    expect = [
        ("beep 440 Hz, alert volume 70, volume 100", 2000, [(440, TONE_AMP * gain(70) * gain(100))], 5),
        ("stream 1000 Hz from 44.1 kHz, volume 50", 1500, [(1000, TONE_AMP * gain(50))], 5),
        ("two streams, 440 Hz and 1500 Hz from 8 kHz", 2000, [(440, TONE_AMP * gain(50)), (1500, TONE_AMP * gain(50))], 30),
        None,                                       # the killed player: looked at below
        ("process: 880 Hz through /dev/dsp from 44.1 kHz, volume 50", 1000, [(880, TONE_AMP * gain(50))], 5),
    ]
    for item, (a, b) in zip(expect, found):
        if item is None:
            continue
        name, ms, tones, tol = item
        x = left[a:b]
        got_ms = len(x) / RATE * 1000
        print(f"     {name}: {got_ms:.1f} ms")
        check(f"{name}: length {ms} ms", abs(got_ms - ms) <= tol, f"{got_ms:.1f} ms")
        body = x[RATE // 20:len(x) - RATE // 20]    # without the fades at both ends
        if len(body) < RATE // 100:                 # a fragment: nothing to measure, the length has failed
            continue
        for hz, peak in tones:
            got = level(body, hz)
            print(f"       {hz} Hz at level {got:.0f} (expected {peak:.0f})")
            check(f"{name}: {hz} Hz at the expected level", abs(got - peak) <= peak * 0.03, f"{got:.0f}, expected {peak:.0f}")
        if len(tones) == 1:
            hz = crossings_hz(body)
            print(f"       measured {hz:.2f} Hz, peak {max(abs(v) for v in body)}")
            check(f"{name}: measured frequency", abs(hz - tones[0][0]) <= 0.5, f"{hz:.2f} Hz")
            check(f"{name}: peak", abs(max(abs(v) for v in body) - tones[0][1]) <= tones[0][1] * 0.03)
            jump = worst_break(body, tones[0][0])
            print(f"       largest break in the wave: {jump:.1f} ({jump / tones[0][1] * 100:.2f}% of the peak)")
            check(f"{name}: the wave is unbroken", jump <= tones[0][1] * 0.02, f"{jump:.1f}")
        # nothing else in it: the level at frequencies that were not played is far below
        other = max(level(body, hz) for hz in (300, 620, 2500, 5000))
        check(f"{name}: no other tone", other < tones[0][1] * 0.02, f"level {other:.0f}")
        quiet = longest_silence(body)
        print(f"       longest silence inside: {quiet} samples")
        check(f"{name}: no gap", quiet <= (12 if len(tones) > 1 else 4), f"{quiet} samples of silence")
    if len(found) >= 4:
        a, b = found[3]
        print(f"     killed player: {(b - a) / RATE * 1000:.0f} ms of 700 Hz before it was stopped")
        check("killed player: it played 700 Hz, then stopped early", 500 <= (b - a) / RATE * 1000 <= 6000
              and level(left[a + 2400:b - 2400], 700) > 1000)

    # the alert cases: cut the recording at the markers
    # a marker is told by its shape, not its level: it is played at whatever the alert volume then is
    marks = [(a, b) for a, b in found
             if 0.09 * RATE <= b - a <= 0.11 * RATE and level(left[a:b], MARKER_HZ) > 0.8 * max(map(abs, left[a:b]))]
    check("recording: every marker between the alert cases", len(marks) == len(cases) + 2,
          f"{len(marks)} markers for {len(cases) + 1} cases")

    def check_notes(name, x, expected, peak):
        """x must hold exactly the expected notes; the first one gives the time the others are measured from."""
        notes = sounds(x)
        shown = ", ".join(f"{(a - notes[0][0]) / RATE * 1000:.0f}+{(b - a) / RATE * 1000:.0f}" for a, b in notes)
        check(f"{name}: {len(expected)} notes", len(notes) == len(expected), f"{len(notes)} (start+length ms: {shown})")
        if len(notes) != len(expected) or not notes:
            return
        late = max(abs((a - notes[0][0]) / RATE * 1000 - at) for (a, _), (at, _, _) in zip(notes, expected))
        wrong = max(abs((b - a) / RATE * 1000 - ms) for (a, b), (_, ms, _) in zip(notes, expected))
        check(f"{name}: notes at their times", late <= 2 and wrong <= 3, shown)
        levels = [level(x[a + RATE // 200:b - RATE // 200], hz) for (a, b), (_, _, hz) in zip(notes, expected)]
        top = max(abs(v) for v in x)
        print(f"     {name}: {shown} ms; levels {min(levels):.0f} to {max(levels):.0f}, peak {top} (expected {peak:.0f})")
        check(f"{name}: each note at its frequency and level", all(abs(v - peak) <= peak * 0.03 for v in levels),
              " ".join(f"{v:.0f}" for v in levels))
        check(f"{name}: peak", abs(top - peak) <= peak * 0.03, f"{top}, expected {peak:.0f}")

    if len(marks) == len(cases) + 2:
        segments = [left[marks[i][1]:marks[i + 1][0]] for i in range(len(marks) - 1)]
        for (name, expected, volume), x in zip(cases, segments):
            peak = TONE_AMP * gain(volume)
            if expected:
                check_notes(name, x, expected, peak)
            else:
                check(f"{name}: nothing is played", not sounds(x), f"{len(sounds(x))} sounds")
                print(f"     {name}: peak {max(abs(v) for v in x)}")
        x = segments[-1]
        notes = sounds(x)
        span = (notes[-1][1] - notes[0][0]) / RATE if notes else 0.0
        print(f"     looping alarm: {len(notes)} notes over {span:.2f} s; stopped {looped:.2f} s after the start")
        check("looping alarm: at least three rounds", len(notes) >= 9, f"{len(notes)} notes")
        off = [abs((a - notes[0][0]) / RATE * 1000 - (i // 3 * ALARM_PERIOD + i % 3 * 250))
               for i, (a, _) in enumerate(notes)]
        check("looping alarm: every round on time", bool(off) and max(off) <= 2, f"largest difference {max(off, default=0):.1f} ms")
        check("looping alarm: nothing after it was stopped", span <= looped, f"{span:.2f} s, stopped after {looped:.2f} s")
finally:
    if keep:
        print("recording kept:", wav)
    elif os.path.exists(wav):
        os.remove(wav)

print("FAILED" if failed else "all checks passed")
sys.exit(1 if failed else 0)
