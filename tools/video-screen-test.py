#!/usr/bin/env python3
"""Test of the Video app's full screen and of remembering where a film was left, in the running system
(docs/apps/video.md), with the screenshots of full screen for the design check.

usage: python3 tools/video-screen-test.py [--dir DIR] [--shots DIR] BUILD

BUILD is an image made with `make SOC=qemu-virt AUDIO=1 TEST=1 GUI_W=1280 GUI_H=800 BUILD=<dir>`. Needs ffmpeg with
libvpx and libopus. QEMU settings are those of tools/video-sound-test.py. The clip and the machine's disk are removed
at the end."""
import argparse
import os
import re
import sys
import tempfile
import time
from pathlib import Path

import importlib.util

ROOT = Path(__file__).resolve().parent.parent
spec = importlib.util.spec_from_file_location("sound_test", ROOT / "tools/video-sound-test.py")
sound = importlib.util.module_from_spec(spec)
spec.loader.exec_module(sound)
check, note = sound.check, sound.note

FILM = "boat.webm"
POSITIONS = "/root/.appdata/video/positions"


def wait(what, condition, seconds=10.0):
    end = time.time() + seconds
    while time.time() < end:
        value = condition()
        if value:
            return value
        time.sleep(0.2)
    raise AssertionError(f"timed out: {what}")


def make_film(folder):
    """150 seconds, longer than the two minutes under which no position is kept."""
    sound.ffmpeg("-f", "lavfi", "-i", "testsrc2=size=640x360:rate=30:duration=150",
                 "-f", "lavfi", "-i", "sine=frequency=300:sample_rate=48000:duration=150", "-ac", "2", *sound.VP9,
                 "-b:v", "300k", *sound.OPUS, str(folder / FILM))
    (folder / "boat.srt").write_text("1\n00:00:00,000 --> 00:02:30,000\nThe boat should have been back by now.\n")


def full(vm):
    w = vm.window(title=FILM)
    return (w.x, w.y, w.w, w.top) == (0, 0, vm.screen[0], 0) and w.h == vm.screen[1]


def until_full(vm, on):
    wait("full screen" if on else "the window", lambda: full(vm) == on)


def bar_shown(vm):
    """The bar's strip is one flat colour between its buttons; the film there is not."""
    w = vm.window(title=FILM)
    img = vm.screendump()
    y = w.y + w.top + w.h - 26
    colours = {img.px(x, y) for x in range(w.x + 40, w.x + w.w - 200, 7)}
    # black is the strip below a film that does not have the screen's shape, not the bar
    return len(colours) == 1 and (0, 0, 0) not in colours


def playing(vm):
    """The bar hides only while the film plays."""
    vm.move(400, 300)
    time.sleep(3)
    return not bar_shown(vm)


def stored(vm):
    """The remembered position of the film, in milliseconds, or None."""
    for line in vm.out(f"cat {POSITIONS}").splitlines():
        if line.rstrip().endswith("/" + FILM):
            return int(line.split()[2])
    return None


def open_film(vm):
    vm.launch(f"video /{FILM}", title=FILM, timeout=30)
    time.sleep(1.5)


def close_film(vm):
    w = vm.window(title=FILM)
    if full(vm):
        vm.key("esc")
        until_full(vm, False)
        w = vm.window(title=FILM)
    vm.close_window(w)
    wait("both processes end", lambda: not [p for p in vm.ps() if p[2] == "video"])


def keys_and_pointer(vm):
    open_film(vm)
    before = vm.window(title=FILM)
    place = (before.x, before.y, before.w, before.h)
    for key, back in (("f", "esc"), ("f11", "f11"), ("f", "meta_l")):
        vm.key(key)
        until_full(vm, True)
        time.sleep(0.5)
        vm.key(back)
        until_full(vm, False)
        w = vm.window(title=FILM)
        check(f"{key} fills the screen, {back} gives the window back", (w.x, w.y, w.w, w.h) == place, str(w))
        time.sleep(0.5)

    w = vm.window(title=FILM)
    vm.click(w.x + w.w - 19, w.y + w.top + w.h - 14)            # the last button of the bar
    until_full(vm, True)
    time.sleep(0.8)
    vm.click(vm.screen[0] - 19, vm.screen[1] - 14)
    until_full(vm, False)
    check("the button fills the screen and gives it back", True)

    time.sleep(1)
    w = vm.window(title=FILM)
    vm.click(w.x + w.w // 2, w.y + w.top + w.h // 3, double=True)
    until_full(vm, True)
    check("a double click fills the screen and the film plays on", playing(vm))
    vm.click(400, 300, double=True)
    until_full(vm, False)
    check("a double click gives the window back and the film plays on", playing(vm))

    time.sleep(1)
    vm.key("spc")
    time.sleep(0.5)
    w = vm.window(title=FILM)
    vm.click(w.x + w.w // 2, w.y + w.top + w.h // 3, double=True)
    until_full(vm, True)
    check("a double click leaves a paused film paused", not playing(vm))
    close_film(vm)


def resume(vm):
    vm.sh(f"rm {POSITIONS}")
    open_film(vm)
    for _ in range(12):
        vm.key("right")
        time.sleep(0.2)
    time.sleep(2)
    close_film(vm)
    first = stored(vm)
    check("the position is stored as the film closes", first is not None and first > 55_000, str(first))
    open_film(vm)
    time.sleep(3)
    close_film(vm)
    second = stored(vm)
    check("the film starts where it was left", second is not None and second > first + 1_000, f"{first} {second}")
    open_film(vm)
    time.sleep(12)
    third = stored(vm)
    check("it is also stored while the film plays", third is not None and third > second + 5_000, f"{second} {third}")
    for _ in range(20):
        vm.key("right")
        time.sleep(0.2)
    time.sleep(6)
    close_film(vm)
    check("a film seen to its end is forgotten", stored(vm) is None, str(stored(vm)))


def shots(vm, out):
    for theme, dark in (("dark", 1), ("light", 0)):
        vm.out(f"settings set ui.dark {dark}")
        vm.sh(f"rm {POSITIONS}")
        time.sleep(1)
        open_film(vm)
        vm.move(400, 300)
        vm.key("f")
        until_full(vm, True)
        time.sleep(0.6)
        vm.screendump(f"full-entry-{theme}")
        time.sleep(4)
        vm.screendump(f"full-hidden-{theme}")
        vm.move(420, 320)
        time.sleep(0.6)
        vm.screendump(f"full-bar-{theme}")
        vm.click(vm.screen[0] - 45, vm.screen[1] - 14)           # the subtitles button
        time.sleep(0.8)
        vm.screendump(f"full-menu-{theme}")
        vm.key("esc")
        time.sleep(0.5)
        check(f"{theme}: Esc closes the menu first", full(vm))
        # the privacy signs over a playing film, and who records
        for kind in ("screen", "camera", "microphone"):
            vm.out(f"privsign begin {kind} video")
        vm.move(420, 320)
        time.sleep(0.8)
        vm.screendump(f"full-signs-{theme}")
        vm.click(vm.screen[0] - 3 - 26, 10)                     # the middle one
        time.sleep(0.8)
        vm.screendump(f"full-signs-popup-{theme}")
        vm.key("esc")
        for kind in ("screen", "camera", "microphone"):
            vm.out(f"privsign end {kind} video")
        time.sleep(3)
        if theme == "dark":                                     # one picture of a ringing alarm's card
            vm.out("notifytest post -s -a -b Stop -b Snooze Wake")
            time.sleep(1.5)
            vm.screendump("full-alarm-dark")
            vm.click(vm.screen[0] - 49, 90)                     # Snooze: the card must not be in the next pictures
            time.sleep(1)
        close_film(vm)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--dir", help="where the logs go (default: a temporary folder)")
    parser.add_argument("--shots", help="copy the screenshots of full screen here")
    parser.add_argument("build")
    args = parser.parse_args()
    out = Path(args.dir or tempfile.mkdtemp(prefix="video-screen-"))
    clips = out / "clips"
    clips.mkdir(parents=True, exist_ok=True)
    make_film(clips)
    server = sound.serve(clips)
    vm, _ = sound.machine(args.build, out, True)
    try:
        sound.fetch(vm, server.server_address[1], [FILM, "boat.srt"])
        keys_and_pointer(vm)
        resume(vm)
        shots(vm, out)
        if args.shots:
            Path(args.shots).mkdir(parents=True, exist_ok=True)
            for png in out.glob("full-*.png"):
                (Path(args.shots) / png.name).write_bytes(png.read_bytes())
    finally:
        vm.stop()
        vm.cleanup()
        server.shutdown()
        for big in [*clips.iterdir(), *out.glob("*.img"), *out.glob("*.wav")]:
            os.unlink(big)
    print(f"video-screen-test: {len(sound.failed)} failed")
    sys.exit(1 if sound.failed else 0)


if __name__ == "__main__":
    main()
