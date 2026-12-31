#!/usr/bin/env python3
"""Screenshots of Software for the comparison with the design boards (tools/design/design-check.py).

  design_shots.py <build dir> <out dir>

The build must be: make BUILD=<build dir> DESIGN_SAMPLE=1 GUI_W=1280 GUI_H=800. Writes, for dark and light:
<theme>-list.png, <theme>-install.png, <theme>-remove.png and <theme>-refused.png. The list is at 304,186 of the
screenshot, the Install and Remove questions at 432,312 and the refusal at 432,328.
"""
import os
import re
import sys
import time

if len(sys.argv) != 3:
    sys.exit(__doc__)

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import qemu_test as t  # noqa: E402  (it takes the build and output directory from the same arguments)


def key(vm, code):
    vm.q("send-key", keys=[{"type": "qcode", "data": code}], **{"hold-time": 40})


# a point of the title bar of the other window when it opens: the second window, or the third (over a question)
SECOND_TITLE, THIRD_TITLE = (612, 273), (640, 297)


def pointer(vm, x, y, click=False):
    """Move the pointer to (x, y) of the 1280 x 800 screen, and click there."""
    vm.q("input-send-event", events=[{"type": "abs", "data": {"axis": "x", "value": x * 32767 // 1279}},
                                     {"type": "abs", "data": {"axis": "y", "value": y * 32767 // 799}}])
    time.sleep(0.3)
    if click:
        button(vm, True)
        button(vm, False)


def button(vm, down):
    vm.q("input-send-event", events=[{"type": "btn", "data": {"down": down, "button": "left"}}])
    time.sleep(0.3)


def shot(vm, name, other=None):
    """A screenshot with the pointer out of every window. The boards draw every window but the one that asks as
    inactive: for those, another window takes the focus and is dragged out of the way first; other is where its
    title bar is when it opens."""
    if other:
        vm.sh("counter &")
        time.sleep(1.5)
        pointer(vm, *other)
        button(vm, True)
        pointer(vm, 1100, 120)
        button(vm, False)
    pointer(vm, 1250, 780)
    time.sleep(0.5)
    vm.shot(name)
    if other:
        for pid in pids(vm, "counter"):
            vm.sh("kill %s" % pid)
        time.sleep(0.5)


def main():
    os.makedirs(t.OUT, exist_ok=True)
    with open(t.DISK, "wb") as f:
        f.truncate(64 << 20)
    vm = t.Vm()
    try:
        vm.boot()
        for theme, dark in (("dark", 1), ("light", 0)):
            vm.sh("settings set ui.dark %d" % dark)
            vm.sh("software &")
            time.sleep(3)
            shot(vm, "%s-list" % theme, SECOND_TITLE)
            for pid in pids(vm, "software"):
                vm.sh("kill %s" % pid)
            time.sleep(0.5)
            vm.sh("software --sample &")
            time.sleep(3)
            for name in ("install", "remove", "refused"):       # Escape answers one and the next one opens
                shot(vm, "%s-%s" % (theme, name), None if name == "install" else THIRD_TITLE)
                if name != "install":                           # give the question the keyboard again
                    pointer(vm, 450, 350, click=True)
                key(vm, "esc")
                time.sleep(2)
            for pid in pids(vm, "software"):
                vm.sh("kill %s" % pid)
            time.sleep(0.5)
    finally:
        vm.kill()
    print("screenshots are in %s" % t.OUT)


def pids(vm, name):
    """The process ids of the running programs of that name."""
    return re.findall(r"^\s*(\d+)\s.*\s%s\s" % name, vm.sh("cat /proc/procs")[1], re.M)


if __name__ == "__main__":
    main()
