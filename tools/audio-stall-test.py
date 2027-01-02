#!/usr/bin/env python3
"""Test of sound output that stops (docs/system/audio-design.md, "A device that stops"), in the running system.

usage: tools/audio-stall-test.py BUILD          (BUILD is an image made with `make AUDIO=1 TESTS=1 BUILD=<dir>`)

The build decides the sound device: virtio-sound for ARM64, Intel HDA for a PC build (run with ARCH=amd64 or
without ARCH). A PC build gets a third machine: an HDA controller with no codec behind it.

Two QEMU machines (three for a PC), none of which touches a loudspeaker of this computer:

  1. a virtio-sound device on QEMU's "none" backend. `sndfault on` makes the audio layer behave as if the
     device took no more samples: within a second or two the output is "stalled", the streams go on at 48 kHz
     by the clock, a process's writes and positions go on (the whole of dsptest passes), and /dev/mixer says
     so. `sndfault off`: the output is "ok" again and the same stream goes on.
  2. no sound device at all: /proc/audio and /dev/mixer say "none", and streams play on by the clock all the
     same, so that a program's position moves.

On the first machine, in an image also built with TEST=1 (for the screen text): the Music app with a stalled
output. Its position leaves 0:00 and goes on, a red icon stands in the player bar, and it goes away
when the output returns. (The Video app: tools/video-sound-test.py --only stalled.)

A host output that stops cannot be made in a test; the switch stands in for it. The song reaches the machine
from a server of this script on 127.0.0.1, which only QEMU's own network can use. It is an MP3 where this computer
has `lame`, else a WAV file."""
import http.server
import math
import os
import shutil
import re
import struct
import subprocess
import sys
import threading
import time
import wave
from functools import partial
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tests"))
if len(sys.argv) == 2 and (Path(sys.argv[1]) / "c3os.elf").exists():
    with open(Path(sys.argv[1]) / "c3os.elf", "rb") as f:
        if struct.unpack_from("<H", f.read(20), 18)[0] == 62:        # the ELF machine: x86-64
            os.environ["ARCH"] = "amd64"
from c3test.vm import Vm, load_arch  # noqa: E402

PC = load_arch().SOC == "qemu-pc"
MP3 = shutil.which("lame") is not None
SONG = "tone.mp3" if MP3 else "tone.wav"

RATE = 48000
failed = []


def check(name, ok, detail=""):
    print(("ok   " if ok else "FAIL ") + name + ("" if ok or not detail else f"\n     {detail}"), flush=True)
    if not ok:
        failed.append(name)


def proc_audio(vm):
    """/proc/audio: (output state, frames of the first stream or None, the text)."""
    t = vm.out("cat /proc/audio")
    state = re.search(r"^output (\w+)", t, re.M)
    frames = re.search(r"^stream .* frames (\d+)", t, re.M)
    return state and state.group(1), frames and int(frames.group(1)), t


def rate(vm, seconds=3):
    """Frames per second of the first stream, by the guest's own clock."""
    def sample():
        t = vm.out("cat /proc/uptime; cat /proc/audio")
        up = re.search(r"^\s*(\d+(?:\.\d+)?)", t, re.M)
        return float(up.group(1)), int(re.search(r"^stream .* frames (\d+)", t, re.M).group(1))
    t0, f0 = sample()
    time.sleep(seconds)
    t1, f1 = sample()
    return (f1 - f0) / (t1 - t0)


def wait_state(vm, state, seconds):
    end = time.time() + seconds
    while time.time() < end:
        if proc_audio(vm)[0] == state:
            return True
        time.sleep(0.2)
    return False


def background(vm, cmd):
    """Start a command in the background; its task number."""
    _, t = vm.sh(cmd + " &")
    job = re.search(r"^\[(\d+)\]", t, re.M)
    return job and job.group(1)


def serve(folder):
    """A song of 60 s for the guest to fetch; the server."""
    with wave.open(str(folder / "tone.wav"), "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(RATE)
        second = b"".join(struct.pack("<h", int(8000 * math.sin(2 * math.pi * 440 * i / RATE))) for i in range(RATE))
        w.writeframes(second * 60)
    if MP3:
        subprocess.run(["lame", "--quiet", "-b", "64", str(folder / "tone.wav"), str(folder / SONG)], check=True)

    class Quiet(http.server.SimpleHTTPRequestHandler):
        def log_message(self, *a):
            pass

    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), partial(Quiet, directory=str(folder)))
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server


def music(vm, port):
    if vm.sh("wininfo")[0] != 0:
        print("     Music: not run (the image has no test hooks: build with TEST=1)")
        return
    for _ in range(30):
        if "10.0.2." in vm.out("ifconfig"):
            break
        time.sleep(1)
    vm.out(f"mkdir -p /root/Music; wget http://{vm.arch.HOST_ADDR}:{port}/{SONG} -O /root/Music/{SONG}", 120)
    print(f"     the song: {SONG}")
    vm.out("sndfault on")
    window = vm.launch("music", title="Music", timeout=30)
    vm.click_text("Songs", window, timeout=30)
    vm.click_text("tone", window, exact=False, timeout=20, double=True)
    time.sleep(2)

    def red():
        """Is there a red icon where the player bar has its volume icon? (TEXT_RED, dark or light)"""
        w = vm.window(pid=window.pid)
        shot = vm.screendump()
        reds = [(217, 130, 138), (162, 67, 77)]
        x0, y0 = w.x + w.w - 101, w.y + w.top + w.h - w.top - 56
        return any(max(abs(a - b) for a, b in zip(shot.px(x, y), r)) < 30
                   for x in range(x0, x0 + 16) for y in range(y0, min(w.y + w.top + w.h, shot.h)) for r in reds)

    def bar():
        """(the place in seconds, whether the bar shows that there is no sound)."""
        texts = [t.s for t in vm.texts() if t.pid == window.pid]
        times = [int(m.group(1)) * 60 + int(m.group(2)) for m in (re.fullmatch(r"(\d+):(\d\d)", s) for s in texts) if m]
        return (min(times) if times else None), red()

    first, said = bar()
    vm.screendump("music-stalled")
    time.sleep(5)
    later, _ = bar()
    check("Music, stalled: the position leaves 0:00 and goes on", bool(first) and later and later >= first + 3,
          f"{first} s, then {later} s")
    check("Music, stalled: the red icon stands in the bar", said)
    vm.out("sndfault off")
    time.sleep(3)
    now, said = bar()
    check("Music: the output is back, the icon is gone and the song went on", not said and now and later
          and now > later, f"{now} s, red icon: {said}")
    vm.close_all_windows()


def machine(build, out, name, sound):
    vm = Vm(str(out), kernel=str(Path(build) / load_arch().KERNEL), name=name)
    device = (["-device", "ich9-intel-hda", "-device", "hda-duplex,audiodev=a0"] if PC
              else ["-device", "virtio-sound-device,audiodev=a0"])
    if sound:
        vm.extra_args = list(vm.arch.NET_ARGS) + ["-audiodev", "none,id=a0"] + (device if sound is True else sound)
    vm.boot(fresh_disk=True, timeout=240 if PC else 90)
    return vm


def stalls(vm):
    state, _, t = proc_audio(vm)
    check("at start the output is ok", state == "ok", t)
    check("/dev/mixer says ok", "output 1" in vm.out("dsptest output"))
    player = background(vm, "play -t 440 60000")
    time.sleep(1)
    r = rate(vm)
    check("a stream plays at 48 kHz", abs(r - RATE) < RATE * 0.1, f"{r:.0f} frames/s")

    mark = vm.mark()
    vm.out("sndfault on")
    check("the device takes nothing: stalled within 2 s", wait_state(vm, "stalled", 2), proc_audio(vm)[2])
    check("the console says so once", vm.since(mark).count("takes no sound") == 1)
    r = rate(vm)
    print(f"     stalled: {r:.0f} frames/s")
    check("stalled: the stream goes on at 48 kHz by the clock", abs(r - RATE) < RATE * 0.05, f"{r:.0f} frames/s")
    check("/dev/mixer says stalled", "output 2" in vm.out("dsptest output"))
    status, t = vm.sh("dsptest", 60)
    check("stalled: dsptest passes (writes, positions, pause, reset, sync)", status == 0 and "all passed" in t,
          "\n".join(line for line in t.splitlines() if "FAIL" in line or line.startswith("dsptest")))
    time.sleep(6)                       # past the first restart of the device
    state, before, t = proc_audio(vm)
    check("still stalled after the device was restarted, the stream is open", state == "stalled" and bool(before), t)

    mark = vm.mark()
    vm.out("sndfault off")
    check("the device takes sound again: ok within 3 s", wait_state(vm, "ok", 3), proc_audio(vm)[2])
    check("the console says so", "takes sound again" in vm.since(mark))
    _, after, t = proc_audio(vm)
    check("the same stream went on, not back", bool(after and before) and after > before, t)
    r = rate(vm)
    check("... at 48 kHz", abs(r - RATE) < RATE * 0.1, f"{r:.0f} frames/s")

    vm.out("kill " + player)
    time.sleep(1)
    t = vm.out("cat /proc/audio")
    check("afterwards: no stream, device stopped", "stream " not in t and " running 0 " in t, t)
    # stalled with nothing left to play, then a new sound: it moves at once, without finding out again
    vm.out("sndfault on")
    background(vm, "play -t 440 3000")
    check("a second stall is found", wait_state(vm, "stalled", 3))
    time.sleep(4)
    check("a sound ends by itself while stalled", "stream " not in vm.out("cat /proc/audio"))
    started = time.time()
    status, t = vm.sh("dsptest tone 880 1000 48000", 20)
    took = time.time() - started
    check("stalled before it starts: a 1 s sound is written in about its own time", status == 0 and took < 4,
          f"{took:.1f} s; {t}")
    check("a notification and an alert do no harm", vm.sh("notify send Stalled; beep alarm")[0] == 0)


def no_device(vm):
    t = vm.out("cat /proc/audio")
    check("no device: /proc/audio says none", "device none" in t and "output none" in t, t)
    check("no device: /dev/mixer says none", "output 0" in vm.out("dsptest output"))
    background(vm, "play -t 440 20000")
    time.sleep(1)
    r = rate(vm)
    check("no device: a stream plays at 48 kHz by the clock", abs(r - RATE) < RATE * 0.05, f"{r:.0f} frames/s")
    status, t = vm.sh("dsptest", 60)
    check("no device: dsptest passes", status == 0 and "all passed" in t,
          "\n".join(line for line in t.splitlines() if "FAIL" in line or line.startswith("dsptest")))


def no_codec(vm):
    log = vm.since(0)
    check("no codec: the driver says so in one line", log.count("no codec answered") == 1, log[-2000:])
    no_device(vm)


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    out = Path(sys.argv[1]) / "audio-stall-test"
    out.mkdir(parents=True, exist_ok=True)
    server = serve(out)
    machines = [("stall", True, stalls), ("nodevice", False, no_device)]
    if PC:
        machines.append(("nocodec", ["-device", "ich9-intel-hda"], no_codec))
    for name, sound, test in machines:
        vm = None
        try:
            vm = machine(sys.argv[1], out, name, sound)
            test(vm)
            if name == "stall":
                music(vm, server.server_address[1])
        except Exception as e:  # noqa: BLE001
            check(name, False, str(e)[-1500:])
        finally:
            if vm:
                vm.cleanup()
    print(f"\n{len(failed)} failed" + (f": {', '.join(failed)}" if failed else ""))
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
