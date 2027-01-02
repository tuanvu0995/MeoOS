#!/usr/bin/env python3
"""Screenshots of the Bluetooth control on the bar and of the Bluetooth page of System Settings, beside the design
boards (docs/drivers/bluetooth.md). The image shows the scenes of the boards instead of the live state: `bt sample <n>`.

usage: python3 tools/bt-ui-shots.py --design DIR --out DIR BUILD

BUILD is an image made with `make SOC=qemu-pc DESIGN_SAMPLE=1 TEST=1 GUI_W=1280 GUI_H=800 BUILD=<dir>` (ARCH=amd64
in the environment). DIR of --design holds the boards: "Wi-Fi and Bluetooth in the bar, light@1x.png" (and dark)
and "Bluetooth, light@1x.png". --out gets one PNG per scene and theme: the board's part at the left, the
screenshot at the right. It also checks that the popup and the page answer clicks."""
import os
import argparse
import shutil
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tests"))
sys.path.insert(0, str(ROOT / "tools"))
from c3test.vm import Image, Vm, load_arch  # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'sdk', 'tools'))   # the SDK's tools
from c3icon import read_png  # noqa: E402

BAR = 24
POPUP_W = 272
# on the bar boards: the scenes (name, sample, left and top of the panel, the bt cell's middle), 480 x 232 each
BAR_SCENES = (("connected", 1, 16, 696, 299), ("connecting", 2, 512, 696, 795), ("off", 3, 1008, 696, 1291))
PANEL = (480, 232)
# the passkey dialog on the board: its window
DIALOG = (392, 968, 360, 160)
HOT_ROW = BAR + 4 + 28 + 9 + 20 + 24 + 12       # the second device row: the board shows it under the pointer
failed = []


def check(name, ok, detail=""):
    print(("ok   " if ok else "FAIL ") + name + ("" if ok or not detail else f"\n     {detail}"), flush=True)
    if not ok:
        failed.append(name)


def board(path):
    w, h, rows = read_png(path)
    return Image(w, h, bytes(v for row in rows for p in row for v in p[:3]))


def crop(img, x, y, w, h):
    """A part of the image; where it is outside, white (the bar's popup sits at the screen's right edge)"""
    lines = []
    for j in range(y, y + h):
        line = b"".join(img.rgb[(j * img.w + i) * 3:(j * img.w + i) * 3 + 3] if 0 <= i < img.w and 0 <= j < img.h
                        else b"\xff\xff\xff" for i in range(x, x + w))
        lines.append(line)
    return Image(w, h, b"".join(lines))


def beside(left, right, path):
    """The board's part and the screenshot's, side by side with a white gap"""
    gap, h = 16, max(left.h, right.h)
    w = left.w + gap + right.w
    white = b"\xff\xff\xff"
    lines = []
    for y in range(h):
        a = left.rgb[y * left.w * 3:(y + 1) * left.w * 3] if y < left.h else white * left.w
        b = right.rgb[y * right.w * 3:(y + 1) * right.w * 3] if y < right.h else white * right.w
        lines.append(a + white * gap + b)
    Image(w, h, b"".join(lines)).save_png(str(path))


def bt_cell(vm):
    return vm.wininfo()[1].get("bt", (-1, -1))


def open_popup(vm):
    x, y = bt_cell(vm)
    if vm.wininfo()[1]["popup"] == 0:
        vm.click(x, y)
        time.sleep(0.8)
    return x


def close(vm):
    vm.key("esc")
    time.sleep(0.5)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("build")
    parser.add_argument("--design", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="bt-ui-"))
    arch = load_arch()
    vm = Vm(str(work), kernel=str(Path(args.build) / arch.KERNEL), name="bt")
    vm.disk_mb = 256
    try:
        vm.start(fresh_disk=True)
        vm.wait_boot(90)
        time.sleep(3)       # the display server's message comes after the prompt
        vm.login()
        vm.out("bt sample 1")
        time.sleep(1)
        check("the bar shows the Bluetooth cell", bt_cell(vm)[0] > 0, str(vm.wininfo()[1]))
        for dark in (0, 1):
            theme = "dark" if dark else "light"
            boards = board(args.design / f"Wi-Fi and Bluetooth in the bar, {theme}@1x.png")
            vm.out(f"settings set ui.dark {dark}")
            for name, n, px, py, cell in BAR_SCENES:
                vm.out(f"bt sample {n}")
                time.sleep(1)
                x = open_popup(vm)
                vm.move(x - 200, HOT_ROW if n == 1 else 500)
                time.sleep(0.8)
                left = x - (cell - px)
                image = crop(vm.screendump(), left, 0, *PANEL)
                part = crop(boards, px, py, *PANEL)
                beside(part, image, args.out / f"bar-{name}-{theme}.png")
                close(vm)
        vm.out("settings set ui.dark 0")
        # the popup answers: the switch turns Bluetooth off, the settings row opens System Settings
        vm.out("bt sample 1")
        time.sleep(1)
        x = open_popup(vm)
        vm.click(x + 12 - 9 - 15, BAR + 4 + 14)
        time.sleep(1)
        check("the popup's switch turns Bluetooth off", "adapter: off" in vm.out("bt"), vm.out("bt"))
        close(vm)
        vm.out("bt sample 1")
        time.sleep(1)
        x = open_popup(vm)
        vm.click(x - 100, BAR + 4 + 28 + 9 + 20 + 4 * 24 + 9 + 12)
        window = vm.wait_window("System Settings", timeout=30)
        time.sleep(2)
        check("Bluetooth settings... opens the Bluetooth page", vm.has_text("Visible as", window))
        vm.out("bt sample 4")
        page = board(args.design / "Bluetooth, light@1x.png")
        for dark in (0, 1):
            theme = "dark" if dark else "light"
            vm.out(f"settings set ui.dark {dark}")
            time.sleep(1.5)
            vm.move(1000, 700)
            time.sleep(0.8)
            w = vm.window("System Settings")
            image = crop(vm.screendump(), w.x, w.y, page.w, page.h)
            if dark:        # there is no dark board of the page
                image.save_png(str(args.out / "settings-dark.png"))
            else:
                beside(page, image, args.out / "settings-light.png")
        vm.out("settings set ui.dark 0")
        vm.out("bt sample 5")
        dialog = vm.wait_window("Bluetooth", timeout=10)
        time.sleep(1.5)
        check("a passkey shows in a window", vm.has_text("605 118", dialog), str(vm.windows()))
        for dark in (0, 1):
            theme = "dark" if dark else "light"
            vm.out(f"settings set ui.dark {dark}")
            time.sleep(1.5)
            boards = board(args.design / f"Wi-Fi and Bluetooth in the bar, {theme}@1x.png")
            d = vm.window("Bluetooth")
            image = crop(vm.screendump(), d.x, d.y, DIALOG[2], DIALOG[3])
            part = crop(boards, *DIALOG)
            beside(part, image, args.out / f"passkey-{theme}.png")
    finally:
        vm.cleanup()
        shutil.rmtree(work, ignore_errors=True)
    print("FAILED: " + ", ".join(failed) if failed else "all passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
