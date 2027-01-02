#!/usr/bin/env python3
"""Test of the Video app's sound in the running system (docs/apps/video.md, "Tests").

Makes short clips with ffmpeg, serves them to a QEMU machine, plays them there and listens to what QEMU writes to a
.wav file, so nothing is heard on this computer. The offset between picture and sound is measured from outside: a clip
flashes white and beeps at the same moments, and the script notes when the flash shows in a screen dump and when the
beep arrives in the .wav file.

usage: python3 tools/video-sound-test.py [--dir DIR] [--only NAME,...] BUILD

BUILD is an image made with `make SOC=qemu-virt AUDIO=1 TEST=1 TESTS=1 BUILD=<dir>` (the PC: SOC=qemu-pc, and
ARCH=amd64 in the environment). Needs ffmpeg with libvpx, libsvtav1, libopus and aac (on a machine without it: clips made
elsewhere, in --dir/clips). QEMU runs with 2 cores; on an Apple computer
C3_QEMU_EXTRA="-M virt,gic-version=3,highmem-ecam=off -accel hvf -cpu host" runs it on the real processor.
"""
import argparse
import http.server
import math
import os
import re
import struct
import subprocess
import sys
import threading
import time
from functools import partial
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tests"))
from c3test.vm import Vm, load_arch  # noqa: E402

PORTS = range(55100, 55200)
RATE = 48000
VP9 = ["-c:v", "libvpx-vp9", "-cpu-used", "8", "-deadline", "realtime"]
AV1 = ["-c:v", "libsvtav1", "-preset", "10"]
VP8 = ["-c:v", "libvpx", "-cpu-used", "8", "-deadline", "realtime"]
OPUS = ["-c:a", "libopus", "-b:a", "96k"]
# name: (video codec, sound codec, tone in Hz or None, QuickTime name of the sound to put into the file)
CLIPS = {
    "av1-opus.webm": (AV1, OPUS, 440, None),
    "vp9-opus.webm": (VP9, OPUS, 600, None),
    "vp9-vorbis.webm": (VP9, ["-c:a", "vorbis", "-strict", "-2", "-ac", "2"], 760, None),
    "av1-aac.mp4": (AV1, ["-c:a", "aac", "-b:a", "128k"], None, None),       # no AAC decoder: no sound
    "pcm16le.mov": (VP9, ["-c:a", "pcm_s16le", "-f", "mp4"], 1080, b"sowt"),
    "pcm16be.mov": (VP9, ["-c:a", "pcm_s16be", "-f", "mp4"], 1240, b"twos"),
    "pcm24be.mov": (VP9, ["-c:a", "pcm_s24be", "-f", "mp4"], 1400, b"in24"),
    "silent.webm": (VP8, None, None, None),
    "aac-44100.mp4": (VP9, ["-c:a", "aac", "-b:a", "128k", "-ar", "44100"], None, None),   # no sound
}
SECONDS = 6
FLASH_SECONDS = 150
NOTES = []
failed = []


def check(name, ok, detail=""):
    print(("ok   " if ok else "FAIL ") + name + ("" if ok or not detail else f"\n     {detail}"), flush=True)
    if not ok:
        failed.append(name)


def note(text):
    print("     " + text, flush=True)
    NOTES.append(text)


def ffmpeg(*args):
    subprocess.run(["ffmpeg", "-v", "error", "-y", *args], check=True, capture_output=True)


def make_clips(folder):
    for name, (video, sound, tone, entry) in CLIPS.items():
        path = folder / name
        if path.exists():
            continue
        args = ["-f", "lavfi", "-i", f"testsrc2=size=480x270:rate=30:duration={SECONDS}"]
        if tone:
            args += ["-f", "lavfi", "-i", f"sine=frequency={tone}:sample_rate={RATE}:duration={SECONDS}",
                     "-af", "volume=3,aformat=channel_layouts=stereo"]
        made = path.with_suffix(".tmp.mp4") if entry else path
        ffmpeg(*args, *video, *(sound or []), str(made))
        if entry:
            # ffmpeg writes uncompressed sound beside VP9 only as MP4 ("ipcm"); QuickTime's names have the same layout
            data = made.read_bytes()
            assert data.count(b"ipcm") == 1
            path.write_bytes(data.replace(b"ipcm", entry))
            made.unlink()
    flash = folder / "flash.webm"
    if not flash.exists():
        # white from 1.0 to 1.1 s of every 2 s, and a beep of the same length
        ffmpeg("-f", "lavfi", "-i", f"color=black:size=320x180:rate=30:duration={FLASH_SECONDS}",
               "-f", "lavfi", "-i", f"aevalsrc='if(between(mod(t,2),1,1.0999),0.5*sin(2*PI*1000*t),0)'"
               f":s={RATE}:d={FLASH_SECONDS}",
               "-vf", "drawbox=c=white:t=fill:enable='between(mod(t,2),0.999,1.0999)'", "-ac", "2", *VP9, *OPUS,
               str(flash))
    # Vietnamese text as NFD writes it, beside a clip of its own
    if not (folder / "nfd.webm").exists():
        ffmpeg("-i", str(folder / "vp9-opus.webm"), "-c", "copy", str(folder / "nfd.webm"))
    import unicodedata
    line = "Tiếng Việt: Đường đến ngày mới, ở lại đợi."
    (folder / "nfd.srt").write_text("1\n00:00:00,000 --> 00:00:06,000\n" + unicodedata.normalize("NFD", line) + "\n",
                                    encoding="utf-8")


def serve(folder):
    class Quiet(http.server.SimpleHTTPRequestHandler):
        def log_message(self, *a):
            pass

    for port in PORTS:
        try:
            server = http.server.ThreadingHTTPServer(("127.0.0.1", port), partial(Quiet, directory=str(folder)))
        except OSError:
            continue
        threading.Thread(target=server.serve_forever, daemon=True).start()
        return server
    raise SystemExit("no free port")


class Wav:
    """The .wav file QEMU is writing: its new samples (left channel)."""

    def __init__(self, path):
        self.path = path
        self.at = 44

    def read(self):
        try:
            with open(self.path, "rb") as f:
                f.seek(self.at)
                data = f.read()
        except FileNotFoundError:
            return []
        data = data[:len(data) - len(data) % 4]
        self.at += len(data)
        return [s for s, _ in struct.iter_unpack("<hh", data)]


def level_at(samples, hz):
    """Amplitude of a tone in the samples (Goertzel), taking the loudest tenth-of-a-second piece."""
    best = 0.0
    size = RATE // 10
    k = 2 * math.cos(2 * math.pi * hz / RATE)
    for start in range(0, len(samples) - size + 1, size):
        a = b = 0.0
        for s in samples[start:start + size]:
            a, b = s + k * a - b, a
        best = max(best, 2 * math.sqrt(max(a * a + b * b - k * a * b, 0)) / size)
    return best


def machine(build, out, sound, disk_mb=256):
    os.environ.setdefault("C3_MEM", "1G")
    arch = load_arch()
    vm = Vm(str(out), kernel=str(Path(build) / arch.KERNEL), name="video" + ("" if sound else "-mute"))
    vm.disk_mb = disk_mb
    wav = out / f"{vm.name}.wav"
    wav.unlink(missing_ok=True)
    vm.extra_args = list(vm.arch.NET_ARGS)
    if sound:
        vm.extra_args += ["-audiodev", f"wav,id=a0,path={wav},out.frequency={RATE},out.channels=2,out.format=s16",
                          *(["-device", "ich9-intel-hda", "-device", "hda-duplex,audiodev=a0"] if arch.NAME == "amd64"
                            else ["-device", "virtio-sound-device,audiodev=a0"])]
    vm.start(fresh_disk=True)
    vm.wait_boot(90)
    time.sleep(3)       # the display server's message comes after the prompt: on a fast machine it would break what
    vm.login()          # login types (the PC with KVM)
    vm.expect(r"\[gui\] [^\n]*\n", 10, mark=0, what="the display server's start message")
    vm.out("volume 60")  # the levels below are for this volume, not for the default
    if sound:
        # QEMU starts the .wav file anew every time the guest starts its device again, so silent streams that
        # overlap keep the device running for the whole test (play takes at most 60 s)
        vm.sh('sh -c "while true; do play -t 0 60000 & sleep 50; done" &')
        time.sleep(1)
    return vm, Wav(wav)


def fetch(vm, port, names):
    for _ in range(30):
        if "10.0.2." in vm.out("ifconfig"):
            break
        time.sleep(1)
    for name in names:
        vm.out(f"wget http://{vm.arch.HOST_ADDR}:{port}/{name} -O /{name}", timeout=120)


def start(vm, path):
    """Play a file with --stats; its window."""
    return vm.launch(f"video --stats /{path}", title=path, timeout=30)


def kill_videos(vm):
    """End every video process (the shell has no killall): the front parts too, which have no window while a film plays."""
    for pid, _, name in vm.ps():
        if name == "video":
            vm.sh(f"kill {pid}")


def stop(vm, window):
    """Close the window and return the line of figures the program prints."""
    mark = vm.mark()
    vm.close_window(window)
    return vm.expect(r"video: \d+ pictures shown[^\n]*", 10, mark=mark, what="the figures").group(0).strip()


def formats(vm, wav):
    for name, (_, sound, tone, _) in CLIPS.items():
        wav.read()
        window = start(vm, name)
        time.sleep(SECONDS + 1.5)
        line = stop(vm, window)
        time.sleep(0.5)
        heard = wav.read()
        if tone:                # a clip with no tone to look for has no sound this system decodes
            level = level_at(heard, tone)
            seconds = sum(1 for s in heard if abs(s) > 500) / RATE
            check(f"{name}: plays with sound", " with sound" in line and level > 3000 and seconds > SECONDS - 1.5,
                  f"{line}; level {level:.0f}, {seconds:.1f} s of sound")
        else:
            check(f"{name}: plays without sound", " without sound" in line and max(map(abs, heard), default=0) == 0,
                  line)
        note(f"{name}: {line}")


def stalled(vm, wav):
    """A sound device that takes nothing: the film must go on all the same."""
    vm.out("sndfault on")
    try:
        window = start(vm, "vp9-opus.webm")
        time.sleep(SECONDS)
        state = vm.out("cat /proc/audio")
        line = stop(vm, window)
        frames = max((int(f) for f in re.findall(r"^stream .* frames (\d+)", state, re.M)), default=0)
        check("stalled output: the film plays on", "output stalled" in state and int(line.split()[1]) > 100
              and frames > 2 * RATE, f"{line}\n{state}")
        note(f"stalled output: {line}; {frames} frames of sound taken")
    finally:
        vm.out("sndfault off")


def two_windows(vm, wav):
    wav.read()
    first = start(vm, "vp9-opus.webm")
    second = start(vm, "vp9-vorbis.webm")
    time.sleep(4)
    both = wav.read()
    lines = [stop(vm, second), stop(vm, first)]
    check("two windows: both are heard", level_at(both, 600) > 1500 and level_at(both, 760) > 1500,
          f"{level_at(both, 600):.0f} {level_at(both, 760):.0f}; {lines}")
    note(f"two windows: {lines}")


class Sync:
    """Watches the screen and the sound while the flash clip plays."""

    def __init__(self, vm, wav, window):
        self.vm, self.wav, self.window = vm, wav, window
        wav.read()

    def pairs(self, count, limit=20.0):
        """Offsets (picture minus sound, ms) of the next `count` flashes and beeps."""
        vm, w = self.vm, self.window
        x, y = w.x + w.w // 2, w.y + w.top + (w.h - w.top) // 3
        flashes, beeps = [], []
        white, quiet = True, 0
        end = time.time() + limit
        while time.time() < end and (len(flashes) < count or len(beeps) < count):
            before = time.time()
            shot = vm.screendump()
            now = (before + time.time()) / 2
            r, g, b = shot.px(x, y)[:3]
            bright = r > 200 and g > 200 and b > 200
            if bright and not white:
                flashes.append(now)
            white = bright
            chunk = self.wav.read()
            read_at = time.time()
            for i, s in enumerate(chunk):
                if abs(s) < 1500:
                    quiet += 1
                else:
                    if quiet > RATE // 2:
                        # the last sample read was written just now, the others that much before it
                        beeps.append(read_at - (len(chunk) - i) / RATE)
                    quiet = 0
        offsets = []
        for f in flashes:
            if beeps:
                t = min(beeps, key=lambda b: abs(b - f))
                if abs(f - t) < 0.5:
                    offsets.append((f - t) * 1000)
        return offsets


def measure(sync, label):
    offsets = sync.pairs(5)
    if not offsets:
        check(f"sync {label}", False, "no flash and beep were found")
        return
    mean = sum(offsets) / len(offsets)
    check(f"sync {label}: offset below 40 ms", abs(mean) < 40, f"{[round(o) for o in offsets]}")
    note(f"sync {label}: picture minus sound {mean:+.0f} ms (each {[round(o) for o in offsets]})")


def sync(vm, wav):
    # from the beginning: the film must not end early because an earlier test left it somewhere in the middle
    vm.sh("rm /root/.appdata/video/positions")
    window = start(vm, "flash.webm")
    started = time.time()
    s = Sync(vm, wav, window)
    measure(s, "at the start")
    time.sleep(max(0, 122 - (time.time() - started)))
    s.wav.read()
    measure(s, "after 2 minutes")
    # backwards, so that enough of the clip is left to measure
    for n, key in enumerate(("left", "left", "left"), 1):
        vm.key(key)
        time.sleep(1.2)
        s.wav.read()
        measure(s, f"after jump {n}")
    note(stop(vm, window))


def load(vm, wav):
    """The window is dragged while the film plays."""
    wav.read()
    window = start(vm, "flash.webm")
    w = window
    time.sleep(2)
    end = time.time() + 15
    while time.time() < end:
        w = vm.window(pid=window.pid)
        vm.drag(*w.grip, w.grip[0] + 90, w.grip[1] + 70, steps=20)
        w = vm.window(pid=window.pid)
        vm.drag(*w.grip, w.grip[0] - 90, w.grip[1] - 70, steps=20)
    line = stop(vm, window)
    check("dragged window: no underrun", line.endswith(" 0 underruns"), line)
    note(f"dragged for 15 s: {line}; load of this computer {os.getloadavg()[0]:.0f}")


def minimised(vm, wav):
    window = start(vm, "flash.webm")
    time.sleep(2)
    vm.click(*window.minimize)
    time.sleep(1)
    wav.read()
    time.sleep(6)
    heard = wav.read()
    beeps = level_at(heard, 1000)
    check("minimised: the sound goes on", beeps > 1000, f"level {beeps:.0f}")


def volume(vm, wav, out):
    window = start(vm, "vp9-opus.webm")
    time.sleep(1.5)
    vm.key("spc")
    for _ in range(3):
        vm.key("down")
    time.sleep(0.8)
    for dark in (1, 0):
        vm.out(f"settings set ui.dark {dark}")
        time.sleep(1.5)
        vm.screendump(f"video-volume-{'dark' if dark else 'light'}")
    vm.out("settings set ui.dark 1")
    stop(vm, window)
    stored = vm.out("cat /root/.appdata/video/volume 2>/dev/null || find / -name volume").strip()
    check("the volume is stored", stored.startswith("85 0"), stored)
    vm.out("rm /root/.appdata/video/volume")


def subtitles(vm, wav):
    window = start(vm, "nfd.webm")
    time.sleep(2)
    vm.key("spc")
    time.sleep(0.5)
    vm.screendump("video-nfd-subtitles")
    stop(vm, window)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("build")
    parser.add_argument("--dir", type=Path, help="keep clips, logs and pictures here")
    parser.add_argument("--only", help="run only these tests")
    args = parser.parse_args()
    out = args.dir or Path(args.build) / "video-sound-test"
    clips = out / "clips"
    clips.mkdir(parents=True, exist_ok=True)
    make_clips(clips)
    server = serve(clips)
    names = [*CLIPS, "flash.webm", "nfd.webm", "nfd.srt"]
    tests = {"formats": formats, "two": two_windows, "volume": partial(volume, out=out), "subtitles": subtitles,
             "minimised": minimised, "drag": load, "sync": sync, "stalled": stalled, "nodevice": None}
    chosen = args.only.split(",") if args.only else list(tests)

    if set(chosen) - {"nodevice"}:
        vm, wav = machine(args.build, out, sound=True)
        try:
            fetch(vm, server.server_address[1], names)
            for name in chosen:
                if tests[name]:
                    try:
                        tests[name](vm, wav)
                    except Exception as e:  # one broken test does not stop the others
                        check(name, False, str(e)[-1200:])
                    # a film left playing would be heard by the next test
                    vm.close_all_windows()
        finally:
            vm.cleanup()
    if "nodevice" in chosen:
        vm, _ = machine(args.build, out, sound=False)
        try:
            fetch(vm, server.server_address[1], ["vp9-opus.webm"])
            window = start(vm, "vp9-opus.webm")
            time.sleep(SECONDS)
            line = stop(vm, window)
            # the system takes the samples of a machine without a device and drops them: the film plays by that clock
            check("no sound device: the film plays", int(line.split()[1]) > 100, line)
            note(f"no sound device: {line}")
        finally:
            vm.cleanup()
    print(f"\n{len(failed)} failed" + (f": {', '.join(failed)}" if failed else ""))
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
