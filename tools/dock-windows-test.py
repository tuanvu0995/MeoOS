#!/usr/bin/env python3
"""QEMU test of two rules of the dock (docs/ui/dock.md): the Info window belongs to Files, and a resizable window
opens above the dock.

usage: tools/dock-windows-test.py [build directory]     (default: build-arm64, already built)"""
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import guiperf  # noqa: E402

build = os.path.join(guiperf.ROOT, sys.argv[1] if len(sys.argv) > 1 else "build-arm64")
out = os.path.join(build, "dock-windows-test")
os.makedirs(out, exist_ok=True)
DOCK_HALF = 16          # a dock cell is taller than this on each side of its centre
failed = 0


def check(name, ok, detail=""):
    global failed
    print(("ok   " if ok else "FAIL ") + name + ("" if ok else f"\n     {detail}"), flush=True)
    failed += 0 if ok else 1


def opened(before, timeout=30):
    """The window that was not there before, once its app has drawn it."""
    end = time.time() + timeout
    while time.time() < end:
        new = [w for title, w in vm.windows().items() if title not in before]
        if new:
            time.sleep(2)
            return vm.windows()[new[0].title]
        time.sleep(0.3)
    raise TimeoutError(f"no new window: {list(vm.windows())}")


with open(os.path.join(out, "disk.img"), "wb") as f:
    f.truncate(64 << 20)
vm = guiperf.VM(os.path.join(build, "c3os.elf"), os.path.join(out, "disk.img"), out, tag="dock")
try:
    vm.login()
    before = set(vm.windows())
    vm.sh("calendar &")
    w = opened(before)
    bottom = w.y + 2 * (w.btn_y - w.y) + w.h
    check("a resizable window opens above the dock", bottom <= w.chip_y - DOCK_HALF, f"{w}, dock cell at {w.chip_y}")
    vm.shot("calendar.png")

    before = set(vm.windows())
    vm.sh("explorer &")
    files = opened(before)
    before = set(vm.windows())
    vm.sh("fileinfo /etc &")
    info = opened(before)
    files = vm.windows()[files.title]       # the dock moves its cells as apps come
    check("the Info window shares Files' dock entry", info.chip_x == files.chip_x >= 0,
          f"{info} at {info.chip_x}, {files} at {files.chip_x}")
    vm.shot("files-info.png")
finally:
    vm.quit()
sys.exit(1 if failed else 0)
