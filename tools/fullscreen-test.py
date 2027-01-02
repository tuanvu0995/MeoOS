#!/usr/bin/env python3
"""Test of full screen windows in the running system (docs/graphics/gui.md, "Full screen"), with `gtest full`: entering and
every refusal, the line shown after entry, and each way the system ends full screen (Super, focus loss, a prompt, the
lock), with the old place and size coming back, a maximized window's too; what may stand over a full screen window
(an alarm's card and the privacy signs); and the pointer staying a moment after it moved.

usage: python3 tools/fullscreen-test.py [--dir DIR] BUILD

BUILD is an image made with `make SOC=qemu-virt TEST_IMAGE=1 AUDIO=1 BUILD=<dir>`. On an Apple computer
C3_QEMU_EXTRA="-M virt,gic-version=3,highmem-ecam=off -accel hvf -cpu host" runs it on the real processor. The
machine's disk lies in DIR and is removed at the end."""
import argparse
import os
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tests"))
from c3test.vm import Vm  # noqa: E402

WINDOW = (0, 120, 90)           # what `gtest full` paints
HINT = (0x14, 0x17, 0x1D)
CELL, GAP = 24, 2               # a privacy sign and the space between two
failed = []


def check(name, ok, detail=""):
    print(("ok   " if ok else "FAIL ") + name + ("" if ok or not detail else f"\n     {detail}"), flush=True)
    if not ok:
        failed.append(name)


def press(vm, key, pattern):
    """Press a key and return the line that answers it."""
    mark = vm.mark()
    vm.key(*key.split("+"))
    return vm.expect(pattern, 10, mark=mark, what=pattern).group(0).strip()


def place(vm):
    w = vm.window(title="Full")
    return (w.x, w.y, w.w, w.h, w.top, w.maximized)


def colour(img, x, y):
    return tuple(img.px(x, y))[:3]


def is_red(c):
    return c[0] > c[1] + 40 and c[0] > c[2] + 40


def signs(vm, name):
    """Which of the three places at the top right hold a red sign, from the corner leftwards."""
    time.sleep(0.8)
    img = vm.screendump(name)
    return [is_red(colour(img, vm.screen[0] - 3 - k * (CELL + GAP), 3)) for k in range(3)]


def over(vm):
    """With `gtest full` full screen: the pointer, the privacy signs and an alarm's card."""
    w, h = vm.screen
    vm.move(200, 200)                               # the pointer may stand at the next place already: then
    vm.move(400, 300)                               # that move alone would be none
    mark = vm.mark()
    vm.key("x")                                     # the app hides the pointer right after the move
    vm.expect(r"full: now 1 hide 0", 5, mark=mark)
    seen = colour(vm.screendump(), 401, 301)
    time.sleep(1.5)
    gone = colour(vm.screendump(), 401, 301)
    check("the pointer stays a moment after it moved, then hides", seen != WINDOW and gone == WINDOW, f"{seen} {gone}")

    check("no sign while nothing records", signs(vm, None) == [False] * 3)
    for kind in ("microphone", "screen", "camera"):
        vm.out(f"privsign begin {kind} tester")
    check("three signs over full screen", signs(vm, "full-signs") == [True] * 3)
    mark = vm.mark()
    vm.click(w - 3 - (CELL + GAP), 10)
    time.sleep(0.8)
    img = vm.screendump("full-signs-popup")
    check("a click on a sign opens who records, and the window stays full screen",
          colour(img, w - 60, CELL + 12) != WINDOW and vm.window(title="Full").h == h)
    vm.key("esc")
    time.sleep(0.5)
    check("the click did not reach the app", "full: click" not in vm.since(mark))
    for kind in ("microphone", "screen", "camera"):
        vm.out(f"privsign end {kind} tester")
    time.sleep(3)                                   # a sign stays a moment after the last use
    check("the signs go when nothing records", signs(vm, None) == [False] * 3)
    vm.out("settings set sound.input.device test")
    vm.sh("dsptest rec 5000 &")
    time.sleep(0.5)
    check("recording from the microphone lights its sign", signs(vm, None) == [True, False, False])
    time.sleep(8)

    mark = vm.mark()
    vm.out("notifytest post -s -a -b Stop -b Snooze Wake")
    time.sleep(1.5)
    img = vm.screendump("full-alarm")
    x = w - 8 - 140
    rows = [y for y in range(CELL + 8, 200) if colour(img, x, y) != WINDOW]
    check("an alarm's card is shown over full screen, where it stands under the bar",
          bool(rows) and rows[0] == CELL + 8, str(rows[:3]))
    if rows:
        bottom = rows[0]
        while bottom + 1 in rows:
            bottom += 1
        vm.click(x, rows[0] + 8)
        time.sleep(0.8)
        check("a click on the card does not reach the app, and the window stays full screen",
              "full: click" not in vm.since(mark) and vm.window(title="Full").h == h)
        vm.click(w - 30, bottom - 15)               # the last button: Snooze
        vm.expect(r"notifytest\] id=\d+ action=1", 5, mark=mark)
        time.sleep(0.8)
        check("a button of the card answers the alarm",
              colour(vm.screendump(), x, CELL + 16) == WINDOW and vm.window(title="Full").h == h)


def toasts_show(vm, name):
    """A notification posted now appears as a toast: nothing is left of a full screen that has ended."""
    time.sleep(1)
    x, y = vm.screen[0] - 40, 60
    before = colour(vm.screendump(), x, y)
    vm.out("notify send After")
    time.sleep(1)
    check(f"notifications appear again after {name}", colour(vm.screendump(), x, y) != before)
    time.sleep(6)                                   # the toast goes


def gone(vm):
    """The window goes away while full screen: killed, then closed by its program."""
    pid = vm.window(title="Full").pid
    press(vm, "f", r"full: enter [^\n]*")
    time.sleep(0.8)
    vm.sh(f"kill {pid}")
    vm.wait_no_window(title="Full")
    toasts_show(vm, "the full screen window was killed")
    vm.launch("gtest full", title="Full", timeout=30)
    time.sleep(1)
    vm.key("q")
    vm.wait_no_window(title="Full")
    toasts_show(vm, "it closed while full screen")
    vm.launch("gtest full", title="Full", timeout=30)
    time.sleep(1)


def run(vm, out):
    mark = vm.mark()
    vm.launch("gtest full", title="Full", timeout=30)
    check("without a press: refused", vm.expect(r"full: nopress (-?\d+)", 10, mark=mark).group(1) == "-1")
    time.sleep(1)
    before = place(vm)
    screen = None

    line = press(vm, "f", r"full: enter [^\n]*")
    check("a key press opens full screen, and asking again is fine", line == "full: enter 0 again 0 is 1", line)
    time.sleep(0.8)
    screen = vm.screen
    w = vm.window(title="Full")
    check("the window is the screen", (w.x, w.y, w.w, w.h, w.top) == (0, 0, *screen, 0), str(w))
    img = vm.screendump("full-entry")
    check("no top bar", colour(img, 4, 4) == WINDOW and colour(img, screen[0] - 4, 4) == WINDOW)
    check("the line that says how to leave", colour(img, screen[0] // 2 - 110, 28) == HINT, colour(img, screen[0] // 2, 28))
    time.sleep(3)
    img = vm.screendump("full-later")
    check("the line goes after a few seconds", colour(img, screen[0] // 2 - 110, 28) == WINDOW)

    line = press(vm, "x", r"full: now [^\n]*")
    check("the app can hide the pointer while full screen", line == "full: now 1 hide 0", line)
    mark = vm.mark()
    vm.key("meta_l")
    vm.expect(r"full: size 360x220", 10, mark=mark)
    time.sleep(0.5)
    check("Super leaves, and place and size come back", place(vm) == before, f"{place(vm)} {before}")
    line = press(vm, "x", r"full: now [^\n]*")
    check("in a window the pointer cannot be hidden", line == "full: now 0 hide -1", line)

    line = press(vm, "o", r"full: old [^\n]*")
    check("a press older than a second: refused", line == "full: old -1", line)
    line = press(vm, "u", r"full: once [^\n]*")
    check("one press, one entry; leaving always works", line == "full: once 0 off 0 twice -1", line)
    time.sleep(0.8)

    line = press(vm, "n", r"full: focusloss [^\n]*")
    check("another window ends full screen", line == "full: focusloss is 0", line)
    time.sleep(0.8)
    check("restored after focus loss", place(vm) == before, f"{place(vm)} {before}")

    line = press(vm, "p", r"full: prompt [^\n]*")
    check("a prompt ends full screen and holds it off", line == "full: prompt is 0 enter -11", line)
    time.sleep(0.8)
    check("restored after the prompt", place(vm) == before, f"{place(vm)} {before}")

    line = press(vm, "t", r"full: notified")
    time.sleep(1)
    img = vm.screendump("full-notify")
    check("no notification card over full screen", colour(img, screen[0] - 40, 60) == WINDOW)
    time.sleep(5)                                   # its time as a toast is over
    over(vm)
    mark = vm.mark()
    vm.key("meta_l")
    vm.expect(r"full: size 360x220", 10, mark=mark)
    time.sleep(6)                                   # the toast is gone

    w = vm.window(title="Full")
    vm.click(*w.maximize)
    time.sleep(1)
    maximized = place(vm)
    check("maximized", maximized[5], str(maximized))
    press(vm, "f", r"full: enter [^\n]*")
    time.sleep(0.8)
    mark = vm.mark()
    vm.key("meta_l")
    vm.expect(r"full: size \d+x\d+", 10, mark=mark)
    time.sleep(0.8)
    check("a maximized window comes back maximized", place(vm) == maximized, f"{place(vm)} {maximized}")

    gone(vm)

    line = press(vm, "l", r"full: locked [^\n]*")
    check("the lock ends full screen and holds it off", line == "full: locked is 0 enter -1", line)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--dir", help="where the disk and the screenshots go (default: a temporary folder)")
    parser.add_argument("build")
    args = parser.parse_args()
    out = Path(args.dir or tempfile.mkdtemp(prefix="fullscreen-test-"))
    out.mkdir(parents=True, exist_ok=True)
    vm = Vm(str(out), kernel=str(Path(args.build) / "c3os.elf"), name="fullscreen")
    vm.disk_mb = 256
    try:
        vm.boot(fresh_disk=True, timeout=90)
        run(vm, out)
    finally:
        vm.stop()
        vm.cleanup()
        for disk in out.glob("fullscreen*.img"):
            os.unlink(disk)
    print(f"fullscreen-test: {len(failed)} failed")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
