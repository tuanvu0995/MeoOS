#!/usr/bin/env python3
"""What playing costs in the running system (docs/apps/video.md, "Cost"): processor time, pictures dropped and memory for
VP9 and AV1 films of 1280x720 and 1920x1080 at 30 pictures a second, with sound.

usage: python3 tools/video-perf.py [--dir DIR] BUILD

BUILD is an image made with `make SOC=qemu-virt AUDIO=1 TEST=1 GUI_W=1280 GUI_H=800 BUILD=<dir>`. The QEMU settings
are those of tools/video-sound-test.py. The load of this computer is printed beside each figure: the figures mean
little when other programs keep it busy.
"""
import argparse
import importlib.util
import os
import re
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
spec = importlib.util.spec_from_file_location("sound_test", ROOT / "tools/video-sound-test.py")
sound = importlib.util.module_from_spec(spec)
spec.loader.exec_module(sound)

SECONDS = 20
CODECS = {"vp9": (sound.VP9, "webm"), "av1": (sound.AV1, "webm")}
SIZES = {"720p": "1280x720", "1080p": "1920x1080"}


def make_clips(folder):
    names = []
    for codec, (options, ending) in CODECS.items():
        for label, size in SIZES.items():
            path = folder / f"{codec}-{label}.{ending}"
            if not path.exists():
                sound.ffmpeg("-f", "lavfi", "-i", f"testsrc2=size={size}:rate=30:duration={SECONDS}",
                             "-f", "lavfi", "-i", f"sine=frequency=440:sample_rate=48000:duration={SECONDS}",
                             "-ac", "2", *options, *sound.OPUS, str(path))
            names.append(path.name)
    return names


def processes(vm):
    """{pid: (runtime ms, resident kB, private kB)} of the video processes."""
    pids = {pid for pid, _, name in vm.ps() if name == "video"}
    table = {}
    # /proc/procs: PID SERIAL UID THREADS RUNTIME_MS RSS_KB PRIVATE_KB ...
    for line in vm.out("cat /proc/procs").splitlines():
        f = line.split()
        if f[:1] and f[0].isdigit() and int(f[0]) in pids:
            table[int(f[0])] = (int(f[4]), int(f[5]), int(f[6]))
    return table


def load():
    return f"load {os.getloadavg()[0]:.0f}"


def measure(vm, name):
    before_load = load()
    window = sound.start(vm, name)
    time.sleep(3)
    first, began = processes(vm), time.time()
    time.sleep(SECONDS - 8)
    second, ended = processes(vm), time.time()
    time.sleep(6)
    line = sound.stop(vm, window)
    player = window.pid
    share = (second[player][0] - first[player][0]) / ((ended - began) * 1000) * 100
    shown, dropped = (int(n) for n in re.findall(r"\d+", line)[:2])
    print(f"{name}: player {share:.0f} % of one core ({share / 100 * 1000 / 30:.1f} ms per picture), "
          f"{shown} shown, {dropped} dropped; {before_load} before, {load()} after")
    for pid, (_, resident, private) in sorted(second.items()):
        who = "player" if pid == player else "front"
        print(f"     {who}: {resident} kB resident, {private} kB of its own")
    print(f"     {line}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("build")
    parser.add_argument("--dir", type=Path, help="keep clips and logs here")
    args = parser.parse_args()
    out = args.dir or Path(args.build) / "video-perf"
    clips = out / "clips"
    clips.mkdir(parents=True, exist_ok=True)
    names = make_clips(clips)
    server = sound.serve(clips)
    os.environ.setdefault("C3_MEM", "2G")
    vm, _ = sound.machine(args.build, out, sound=True)
    try:
        sound.fetch(vm, server.server_address[1], names)
        for name in names:
            try:
                measure(vm, name)
            except Exception as e:  # one broken film does not stop the others
                print(f"FAIL {name}: {str(e)[-800:]}", flush=True)
                sound.kill_videos(vm)
                vm.close_all_windows()
    finally:
        vm.cleanup()


if __name__ == "__main__":
    main()
