#!/usr/bin/env python3
"""Test of the Music app's engine and window in the running system, and of the vector registers it depends on.

usage: tools/music-qemu-test.py BUILD [--fp-only]
       (BUILD is an image made with `make AUDIO=1 TESTS=1 TEST=1 BUILD=<dir>`; needs ffmpeg with libmp3lame)

On four cores:
  1. six fpprobe at once: every process keeps its vector registers, sums and rounding mode
  2. playcheck plays an MP3, a FLAC and an Ogg Vorbis file in a row (440, 660 and 880 Hz, six seconds each); the
     recording QEMU writes is measured for the length and the pitch of each, and for gaps
  3. the Music app plays each of the three: its position moves

The build decides the sound device (virtio-sound for ARM64, Intel HDA for a PC). No sound reaches this computer
(-audiodev wav). The songs come from a server of this script on 127.0.0.1, which only QEMU's own network can use.
A PC is emulated on a Mac, so the times printed there say nothing about a real one."""
import http.server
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
args = [a for a in sys.argv[1:] if not a.startswith("--")]
if len(args) == 1 and (Path(args[0]) / "c3os.elf").exists():
    with open(Path(args[0]) / "c3os.elf", "rb") as f:
        if struct.unpack_from("<H", f.read(20), 18)[0] == 62:        # the ELF machine: x86-64
            os.environ["ARCH"] = "amd64"
os.environ.setdefault("C3_SMP", "4")
from c3test.vm import Vm, load_arch  # noqa: E402

RATE = 48000
SECONDS = 6
SONGS = (("a.mp3", 440, ["-c:a", "libmp3lame", "-b:a", "128k"]), ("b.flac", 660, ["-c:a", "flac"]),
         ("c.ogg", 880, ["-c:a", "vorbis", "-strict", "-2", "-q:a", "5"]))
PROBES = 6
failed = []


def check(name, ok, detail=""):
    print(("ok   " if ok else "FAIL ") + name + ("" if ok or not detail else f"\n     {detail}"), flush=True)
    if not ok:
        failed.append(name)


def make_songs(folder):
    for name, hz, codec in SONGS:
        subprocess.run(["ffmpeg", "-v", "error", "-y", "-f", "lavfi", "-i",
                        f"sine=frequency={hz}:sample_rate=44100:duration={SECONDS}", "-ac", "2", *codec,
                        str(folder / name)], check=True)


def serve(folder):
    class Quiet(http.server.SimpleHTTPRequestHandler):
        def log_message(self, *a):
            pass

    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), partial(Quiet, directory=str(folder)))
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server


def registers(vm):
    mark = vm.mark()
    vm.sh(" ".join(f"fpprobe {n} 20 &" for n in range(1, PROBES + 1)), 30)
    lines = []
    for n in range(1, PROBES + 1):
        lines.append(vm.expect(rf"fpprobe {n}: (ok|FAIL)[^\n]*\n", 240, mark=mark, what=f"fpprobe {n}").group(0).strip())
    for line in lines:
        print("     " + line)
    check(f"{PROBES} processes on {os.environ['C3_SMP']} cores keep their vector registers",
          all(": ok" in line for line in lines), "; ".join(lines))


def measure(path, size):
    """Of the sound in the first 'size' bytes of the recording (QEMU writes nothing while the device is stopped,
    so what is played later follows without a break): (seconds at each pitch, its length, longest silence in ms)."""
    with open(path, "rb") as f:
        data = f.read(size)
    at = data.index(b"data", 12) + 8
    x = struct.unpack_from(f"<{(len(data) - at) // 2}h", data, at)[0::2]
    start = next(i for i, v in enumerate(x) if abs(v) > 500)
    end = next(i for i in range(len(x) - 1, -1, -1) if abs(x[i]) > 500)
    sound = x[start:end + 1]
    seconds = {hz: 0.0 for _, hz, _ in SONGS}
    block = RATE // 10
    for k in range(0, len(sound) - block + 1, block):
        b = sound[k:k + block]
        ups = [i for i in range(1, block) if b[i - 1] < 0 <= b[i]]
        got = (len(ups) - 1) * RATE / (ups[-1] - ups[0]) if len(ups) > 1 else 0
        for hz in seconds:
            if abs(got - hz) < 8:
                seconds[hz] += 0.1
    # The first 100 ms are left out: the mixer plays a new stream from its first write on, so where the player's
    # second write is late (decoding is slow in an emulated machine) a few silent milliseconds follow the first.
    longest = run = 0
    for v in sound[RATE // 10:]:
        run = run + 1 if abs(v) <= 8 else 0
        longest = max(longest, run)
    return seconds, len(sound) / RATE, longest * 1000 / RATE


def engine(vm):
    t = vm.out("playcheck " + " ".join(f"/root/Music/{name}" for name, _, _ in SONGS), 300)
    for line in t.splitlines():
        if line.startswith("playcheck"):
            print("     " + line.strip())
    done = re.search(r"done in (\d+) ms, (\d+) ms inside the engine, ran dry (\d+) times", t)
    check("playcheck played all three", done is not None and "damaged" not in t, t)
    if done:
        check("the stream never ran dry", done.group(3) == "0", f"{done.group(3)} times")


def window_plays(vm):
    window = vm.launch("music", title="Music", timeout=90)
    vm.click_text("Songs", window, timeout=60)

    def place():
        w = vm.window(pid=window.pid)
        times = [int(m.group(1)) * 60 + int(m.group(2)) for m in
                 (re.fullmatch(r"(\d+):(\d\d)", t.s) for t in vm.texts()
                  if t.pid == window.pid and t.y > w.y + w.h - 70) if m]
        return min(times) if times else None

    for name, _, _ in SONGS:
        title = name.split(".")[0]
        vm.click_text(title, window, timeout=30, double=True)
        time.sleep(1.5)
        first = place()
        time.sleep(2.5)
        later = place()
        check(f"Music plays {name}: its position moves", first is not None and later is not None and later > first,
              f"{first} s, then {later} s")
    vm.screendump("music")
    vm.close_window(window)


def main():
    if len(args) != 1:
        sys.exit(__doc__)
    fp_only = "--fp-only" in sys.argv
    build = Path(args[0])
    out = build / "music-qemu-test"
    files = out / "files"
    files.mkdir(parents=True, exist_ok=True)
    recording = out / "music.wav"
    pc = load_arch().SOC == "qemu-pc"
    size = 0
    vm = Vm(str(out), kernel=str(build / load_arch().KERNEL), name="music")
    vm.disk_mb = 128
    device = (["-device", "ich9-intel-hda", "-device", "hda-duplex,audiodev=a0"] if pc
              else ["-device", "virtio-sound-device,audiodev=a0"])
    vm.extra_args = list(vm.arch.NET_ARGS) + ["-audiodev", f"wav,id=a0,path={recording},out.frequency={RATE},"
                                              "out.channels=2,out.format=s16", *device]
    try:
        vm.boot(fresh_disk=True, timeout=240)
        registers(vm)
        if not fp_only:
            make_songs(files)
            server = serve(files)
            for _ in range(60):
                if "10.0.2." in vm.out("ifconfig"):
                    break
                time.sleep(1)
            vm.out("mkdir -p /root/Music")
            for name, _, _ in SONGS:
                vm.out(f"wget http://{vm.arch.HOST_ADDR}:{server.server_address[1]}/{name} -O /root/Music/{name}", 180)
            vm.out("volume 100")
            engine(vm)
            time.sleep(3)
            size = recording.stat().st_size         # the device has stopped: playcheck's part of the recording
            t = vm.out("cat /proc/audio")
            print("     " + " / ".join(x.strip() for x in t.splitlines() if x.startswith(("device", "position"))))
            window_plays(vm)
    except Exception as e:  # noqa: BLE001
        check("the run", False, str(e)[-2000:])
    finally:
        vm.cleanup()                # QEMU finishes the recording when it stops
    if not fp_only and recording.exists():
        try:
            seconds, total, silence = measure(recording, size)
            print(f"     recording: {total:.2f} s, " + ", ".join(f"{s:.1f} s at {hz} Hz" for hz, s in seconds.items())
                  + f", longest silence inside {silence:.1f} ms")
            for name, hz, _ in SONGS:
                check(f"{name}: {SECONDS} s at {hz} Hz", abs(seconds[hz] - SECONDS) <= 0.3, f"{seconds[hz]:.1f} s")
            check("one sound of the whole length", abs(total - SECONDS * len(SONGS)) <= 0.3, f"{total:.2f} s")
            check("no gap inside", silence < 5, f"{silence:.1f} ms")
        except Exception as e:  # noqa: BLE001
            check("the recording", False, str(e))
        if not failed:
            recording.unlink()
    print(f"\n{len(failed)} failed" + (f": {', '.join(failed)}" if failed else ""))
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
