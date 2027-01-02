#!/usr/bin/env python3
"""Test of the codec add-on in the running system (docs/apps/video.md, "The codec add-on"): H.264, H.265 and AAC through
Debian's FFmpeg in QEMU, amd64.

usage: ARCH=amd64 python3 tools/video-codecs-test.py [--dir DIR] BUILD CODECS

BUILD is an image made with `make SOC=qemu-pc AUDIO=1 TEST=1 TESTS=1 BUILD=<dir>`. CODECS holds what
tools/video-codecs-debian.py made: libs/tree (`libs <CODECS>/libs`) and tools/clips (`tools` and `clips` in
<CODECS>/tools). The libraries are copied to the test disk of the machine and nowhere else.
"""
import argparse
import importlib.util
import os
import re
import shutil
import struct
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
spec = importlib.util.spec_from_file_location("sound_test", ROOT / "tools/video-sound-test.py")
sound = importlib.util.module_from_spec(spec)
spec.loader.exec_module(sound)
check, note = sound.check, sound.note

LIB = "data/codecs/ffmpeg63/lib"
SECONDS = 12
CLIPS = ["h264-aac.mp4", "h264-aac.mkv", "h265-aac.mp4", "h265-10bit-aac.mkv", "h264-opus.mkv", "av1-aac.mp4"]


def wait(what, condition, seconds=30.0):
    end = time.time() + seconds
    while time.time() < end:
        value = condition()
        if value:
            return value
        time.sleep(0.3)
    raise AssertionError(f"timed out: {what}")


def processes(vm, name):
    return sorted(pid for pid, _, found in vm.ps() if found == name)


def titles(vm):
    return [w.title for w in vm.windows()]


def gone(vm):
    wait("no video process is left", lambda: not processes(vm, "video") and not processes(vm, "video-decoder"))


def figures(line):
    """Pictures shown and dropped of the line that --stats prints."""
    found = re.search(r"(\d+) pictures shown, (\d+) dropped", line)
    return int(found.group(1)), int(found.group(2))


def play(vm, name, seconds=SECONDS + 3):
    window = sound.start(vm, name)
    time.sleep(seconds)
    return sound.stop(vm, window)


def dialog(vm, path, shot, seconds=30.0):
    """A file that is refused: a dialog, Enter, nothing is left."""
    vm.sh(f"video /{path} &")
    wait("the dialog", lambda: "Video" in titles(vm) or "Software" in titles(vm), seconds)
    time.sleep(1.5)
    if "Software" in titles(vm):        # the offer to install: closing it is "not installed"
        vm.close_window(vm.window(title="Software"))
        wait("the dialog", lambda: "Video" in titles(vm))
        time.sleep(1.5)
    vm.screendump(shot)
    vm.key("ret")
    gone(vm)


def missing(vm, wav):
    dialog(vm, "h264-aac.mp4", "codecs-missing")
    check("without the add-on an H.264 film is refused and nothing is left", True)
    line = play(vm, "av1-aac.mp4", 4)
    check("without the add-on AAC sound is left out and the film plays", " without sound" in line, line)


def install(vm, port, codecs):
    vm.out(f"mkdir -p /{LIB}")
    for name in sorted(os.listdir(codecs / "libs/tree" / LIB)):
        vm.out(f"wget http://{vm.arch.HOST_ADDR}:{port}/{name} -O /{LIB}/{name}", timeout=300)
    vm.out(f"wget http://{vm.arch.HOST_ADDR}:{port}/version -O /data/codecs/ffmpeg63/version")


def formats(vm, wav):
    for name in CLIPS:
        wav.read()
        line = play(vm, name)
        heard = wav.read()
        shown, dropped = figures(line)
        level = sound.level_at(heard, 440)
        check(f"{name}: plays with sound", " with sound" in line and level > 1000 and shown + dropped >= 350,
              f"{line}; level {level:.0f}")
        note(f"{name}: {line}")


def jumps(vm, wav):
    window = sound.start(vm, "h264-aac.mkv")
    time.sleep(2)
    for key in ("right", "left", "right"):
        vm.key(key)
        time.sleep(1.5)
    vm.key("f")
    time.sleep(2)
    vm.screendump("codecs-full-screen")
    vm.key("esc")
    time.sleep(SECONDS)
    vm.screendump("codecs-end")
    check("jumps, full screen and the end of the film: the player is still there", len(processes(vm, "video")) == 2)
    line = sound.stop(vm, window)
    note(f"jumps: {line}")
    gone(vm)


def killed(vm, wav):
    window = sound.start(vm, "h264-aac.mp4")
    time.sleep(3)
    decoders = processes(vm, "video-decoder")
    check("one decoder for the pictures and one for the sound", len(decoders) == 2, str(decoders))
    for pid in decoders:
        vm.sh(f"kill {pid}")
    time.sleep(3)
    check("with its decoders killed the player is still there", len(processes(vm, "video")) == 2)
    line = sound.stop(vm, window)
    gone(vm)
    check("and closes as ever", True, line)


def damaged(vm, wav):
    for name in ("damaged-h264-aac.mp4", "damaged-h265-aac.mp4", "damaged-av1-aac.mp4"):
        vm.sh(f"video /{name} &")
        wait("a window", lambda: titles(vm))
        time.sleep(SECONDS)
        vm.screendump(name.split(".")[0])
        vm.close_all_windows()
        gone(vm)
        check(f"{name}: no hang, and nothing is left", True)
    dialog(vm, "h264-444.mp4", "codecs-444")
    check("4:4:4 is refused", True)


def restricted(vm, wav):
    out = vm.out("video --check-restriction /h264-aac.mp4", 60)
    check("a restricted player can do nothing more", "restricted player could still do: 0x0" in out, out)
    check("a restricted decoder can do nothing more", "restricted decoder could still do: 0x0" in out, out)


def hang_program():
    """An amd64 ELF image that stands in for Debian's loader and never does anything: a pause loop."""
    code = bytes.fromhex("f390ebfc")    # pause; jmp back
    size = 64 + 56 + len(code)
    head = struct.pack("<4sBBBB8xHHIQQQIHHHHHH", b"\x7fELF", 2, 1, 1, 0, 3, 62, 1, 64 + 56, 64, 0, 0, 64, 56, 1,
                       64, 0, 0)
    load = struct.pack("<IIQQQQQQ", 1, 5, 0, 0, 0, size, size, 0x1000)
    return head + load + code


def other_major(library):
    """libavutil with a version one major higher than the decoder was compiled against."""
    found = list(re.finditer(rb"\xb8..\x3d\x00", library, re.S))    # mov eax, 61.minor.micro: avutil_version()
    assert len(found) == 1, f"{len(found)} places hold libavutil's version"
    at = found[0].start() + 3
    return library[:at] + bytes([library[at] + 1]) + library[at + 1:]


def spoiled(vm, port, served, name, data, test):
    """Run `test` with one library of the add-on replaced by `data`, then put the real one back."""
    (served / "spoiled").write_bytes(data)
    vm.out(f"wget http://{vm.arch.HOST_ADDR}:{port}/spoiled -O /{LIB}/{name}", timeout=300)
    try:
        test()
    finally:
        vm.out(f"wget http://{vm.arch.HOST_ADDR}:{port}/{name} -O /{LIB}/{name}", timeout=300)


def hung(vm, port, served):
    """A decoder that runs and never says anything is given up after a while, and ended."""
    def test():
        dialog(vm, "h264-aac.mp4", "codecs-hung", seconds=90)
        check("a decoder that hangs before it is ready: a dialog, and nothing is left", True)
    spoiled(vm, port, served, "ld-linux-x86-64.so.2", hang_program(), test)


def wrong_version(vm, port, served):
    def test():
        dialog(vm, "h264-aac.mp4", "codecs-version", seconds=60)
        check("another major of FFmpeg's libraries: refused with a dialog, and nothing is left", True)
    spoiled(vm, port, served, "libavutil.so.61", other_major((served / "libavutil.so.61").read_bytes()), test)


def broken(vm, wav):
    """A library that is not one: the decoder ends before it says that it is ready, so it is given nothing."""
    vm.out(f"echo broken > /{LIB}/libavutil.so.61")
    dialog(vm, "h264-aac.mp4", "codecs-broken")
    check("a decoder that never says it is ready: a dialog, and nothing is left", True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--dir", default="video-codecs-test", help="folder for the served files and screenshots")
    parser.add_argument("build")
    parser.add_argument("codecs")
    args = parser.parse_args()
    out, codecs = Path(args.dir).resolve(), Path(args.codecs).resolve()
    served = out / "served"
    served.mkdir(parents=True, exist_ok=True)
    for source in [*(codecs / "libs/tree" / LIB).iterdir(), codecs / "libs/tree/data/codecs/ffmpeg63/version",
                   *(codecs / "tools/clips").iterdir()]:
        shutil.copyfile(source, served / source.name)
    server = sound.serve(served)
    port = server.server_address[1]
    vm, wav = sound.machine(args.build, out, sound=True, disk_mb=1024)
    try:
        sound.fetch(vm, port, sorted(p.name for p in (codecs / "tools/clips").iterdir()))
        def unusable(vm, wav):
            hung(vm, port, served)
            sound.kill_videos(vm)
            wrong_version(vm, port, served)

        # "broken" last: it spoils the installed libraries
        for test in (missing, None, formats, jumps, killed, damaged, restricted, unusable, broken):
            if test is None:
                install(vm, port, codecs)
                continue
            try:
                test(vm, wav)
            except Exception as e:  # one broken test does not stop the others
                check(test.__name__, False, str(e)[-1200:])
                vm.screendump(f"failed-{test.__name__}")
            sound.kill_videos(vm)
            vm.close_all_windows()
        log = vm.out("dmesg")
        for line in log.splitlines():
            if "video-decoder" in line:
                note(line)
    finally:
        vm.cleanup()
        shutil.rmtree(served, ignore_errors=True)
    print(f"\n{len(sound.failed)} failed" + (f": {', '.join(sound.failed)}" if sound.failed else ""))
    sys.exit(1 if sound.failed else 0)


if __name__ == "__main__":
    main()
