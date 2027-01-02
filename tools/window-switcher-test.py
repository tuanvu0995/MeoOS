#!/usr/bin/env python3
"""Test of the window switcher in the running system (Leader+Tab; docs/ui/window-switcher.md): the keys, the order
of last use, the quick tap, cancelling, minimized, private and closing windows, full screen, the lock and trusted prompts,
many windows with scrolling and injected keys.

usage: python3 tools/window-switcher-test.py [--dir DIR] BUILD

BUILD is a test image (`make SOC=qemu-virt TEST_IMAGE=1 BUILD=<dir>`: it has `gtest inj` and `winmany`). The
machine's disk and the screenshots lie in DIR; the disk is removed at the end."""
import argparse
import re
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tests"))
from c3test.vm import Vm  # noqa: E402

PRIVATE_RGB = (0xFF, 0x00, 0x80)
failed = []


def check(name, ok, detail=""):
    print(("ok   " if ok else "FAIL ") + name + ("" if ok or not detail else f"\n     {detail}"), flush=True)
    if not ok:
        failed.append(name)


def keys(vm, *events):
    """(qcode, down) pairs, one QMP message each."""
    for code, down in events:
        vm.qmp_cmd("input-send-event", events=[{"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": code}}}])
        time.sleep(0.05)


def press(vm, code):
    keys(vm, (code, True), (code, False))


def hold(vm, *codes):
    keys(vm, *[(c, True) for c in codes])


def release(vm, *codes):
    keys(vm, *[(c, False) for c in codes])
    time.sleep(0.5)


def tap(vm, *codes):
    """A combination let go at once, well inside the 120 ms: one message for all of it."""
    ev = [{"type": "key", "data": {"down": d, "key": {"type": "qcode", "data": c}}}
          for d, seq in ((True, codes), (False, codes[::-1])) for c in seq]
    vm.qmp_cmd("input-send-event", events=ev)
    time.sleep(0.6)


def state(vm):
    """The switcher as the display server tells it: active, panel, selected, count, box and cells."""
    out = vm.out("wininfo", timeout=60)
    m = re.search(r"switcher active=(\d) panel=(\d) selected=(-?\d+) count=(\d+)", out)
    s = {k: int(v) for k, v in zip(("active", "panel", "selected", "count"), m.groups())}
    s["cells"] = {int(i): (int(x), int(y), int(t)) for i, x, y, t in
                  re.findall(r"cell id=(\d+) at=(-?\d+),(-?\d+) thumb=(\d)", out)}
    return s


def open_switcher(vm, *chord):
    hold(vm, *chord)
    press(vm, "tab")
    time.sleep(0.6)
    return state(vm)


def focused(vm):
    return next((w for w in vm.windows() if w.focus), None)


def focus_title(vm):
    w = focused(vm)
    return w.title if w else None


def window_id(vm, title):
    return vm.window(title).id


def spawn(vm, name, color, mode=""):
    vm.sh(f"gtest inj win {name} {color} {mode} &")
    vm.wait_window(name)
    time.sleep(0.5)


def color_on_screen(vm, rgb):
    img = vm.screendump()
    data = bytes(rgb)
    return sum(1 for y in range(0, img.h, 2) for x in range(0, img.w, 2) if img.px(x, y)[:3] == tuple(data))


def basics(vm):
    for name, color in (("aa", "203040"), ("bb", "405060"), ("cc", "607080")):
        spawn(vm, name, color)
    check("the last window has the keyboard", focus_title(vm) == "cc", str(focus_title(vm)))

    tap(vm, "meta_l", "tab")
    check("tap: the window used before", focus_title(vm) == "bb", str(focus_title(vm)))
    check("tap: nothing is left open", state(vm)["active"] == 0)
    tap(vm, "meta_l", "tab")
    check("tap again: back", focus_title(vm) == "cc", str(focus_title(vm)))

    s = open_switcher(vm, "meta_l")
    ids = {n: window_id(vm, n) for n in ("aa", "bb", "cc")}
    check("held: the panel is up", s["panel"] == 1 and s["count"] == 3, str(s))
    check("held: the previous window is chosen", s["selected"] == ids["bb"], str(s))
    check("held: pictures are made", all(c[2] == 1 for c in s["cells"].values()), str(s["cells"]))
    press(vm, "tab")
    check("Tab: the next older one", state(vm)["selected"] == ids["aa"])
    press(vm, "tab")
    check("Tab on the last goes to the first", state(vm)["selected"] == ids["cc"])
    keys(vm, ("shift", True))
    press(vm, "tab")
    keys(vm, ("shift", False))
    check("Shift+Tab on the first goes to the last", state(vm)["selected"] == ids["aa"])
    press(vm, "left")
    check("Left: one back", state(vm)["selected"] == ids["bb"])
    check("letting go of Shift keeps it open", state(vm)["active"] == 1)
    release(vm, "meta_l")
    check("release: the chosen window has the keyboard", focus_title(vm) == "bb" and state(vm)["active"] == 0,
          str(focus_title(vm)))

    open_switcher(vm, "meta_l")
    press(vm, "esc")
    check("Esc closes", state(vm)["active"] == 0)
    release(vm, "meta_l")
    check("Esc keeps the window", focus_title(vm) == "bb", str(focus_title(vm)))

    open_switcher(vm, "meta_l")
    press(vm, "ret")
    check("Enter chooses", state(vm)["active"] == 0 and focus_title(vm) == "cc", str(focus_title(vm)))
    release(vm, "meta_l")

    s = open_switcher(vm, "meta_l")
    x, y, _ = s["cells"][ids["aa"]]
    vm.click(x, y)
    check("a click on a cell chooses", state(vm)["active"] == 0 and focus_title(vm) == "aa", str(focus_title(vm)))
    release(vm, "meta_l")

    s = open_switcher(vm, "ctrl", "alt")
    check("Ctrl+Alt+Tab opens it", s["panel"] == 1 and s["selected"] == ids["cc"], str(s))
    release(vm, "alt", "ctrl")
    check("and letting go chooses", focus_title(vm) == "cc", str(focus_title(vm)))

    # a held button is a drag: nothing opens
    win = vm.window("cc")
    vm.move(win.x + win.w // 2, win.y + 8)
    vm.button(True)
    hold(vm, "meta_l")
    press(vm, "tab")
    time.sleep(0.4)
    check("not opened while a button is held", state(vm)["active"] == 0)
    vm.button(False)
    release(vm, "meta_l")
    return ids


def minimized_and_closing(vm, ids):
    tap(vm, "meta_l", "m")
    check("minimized", vm.window("cc").minimized)
    was = focus_title(vm)
    s = open_switcher(vm, "meta_l")
    check("the minimized window is listed", ids["cc"] in s["cells"] and s["count"] == 3, str(s))
    while state(vm)["selected"] != ids["cc"]:
        press(vm, "tab")
    release(vm, "meta_l")
    check("choosing it restores it", focus_title(vm) == "cc" and not vm.window("cc").minimized, f"{was} {focus_title(vm)}")

    s = open_switcher(vm, "meta_l")
    victim = s["selected"]
    vm.sh(f"gtest inj close {victim}")
    s = state(vm)
    check("a window closed meanwhile leaves the panel", s["panel"] == 1 and s["count"] == 2 and victim not in s["cells"]
          and s["selected"] != victim, str(s))
    release(vm, "meta_l")
    check("the choice after it is taken", focused(vm) is not None and focused(vm).id == s["selected"])


def privacy(vm):
    spawn(vm, "secret", "%02x%02x%02x" % PRIVATE_RGB, "private")
    spawn(vm, "login", "%02x%02x%02x" % PRIVATE_RGB, "password")
    spawn(vm, "plain", "206020")
    check("the private color is on the screen before", color_on_screen(vm, PRIVATE_RGB) > 100)
    s = open_switcher(vm, "meta_l")
    ids = [window_id(vm, n) for n in ("secret", "login")]
    check("private windows have no picture", all(s["cells"][i][2] == 0 for i in ids), str(s["cells"]))
    check("others have one", s["cells"][window_id(vm, "plain")][2] == 1)
    check("nothing of their content is on the screen, blurred or not", color_on_screen(vm, PRIVATE_RGB) == 0)
    vm.screendump("private")
    release(vm, "meta_l")


def inject(vm, *events):
    """Injected key events (evdev code, down), sent by a program of the signed-in user, as only those may."""
    vm.send(f"su {vm.desktop_user}\r")
    time.sleep(0.5)
    refused = []
    for code, down in events:
        out = vm.sh(f"gtest inj key {code} {down}")[1]
        if "inj r=0" not in out:
            refused.append(out.strip())
    vm.send("exit\r")
    time.sleep(0.8)
    return refused


def full_screen(vm):
    """`gtest full` enters full screen on the key f: the panel is shown over it."""
    vm.launch("gtest full", title="Full", timeout=30)
    time.sleep(1)
    press(vm, "f")
    time.sleep(0.8)

    def is_full():
        w = vm.window("Full")
        return (w.x, w.y, w.top) == (0, 0, 0) and (w.w, w.h) == vm.screen

    check("full screen", is_full())
    s = open_switcher(vm, "meta_l")
    check("the panel opens over full screen, which stays", s["panel"] == 1 and is_full(), str(s))
    press(vm, "esc")
    release(vm, "meta_l")
    check("Esc stays in full screen", is_full())
    open_switcher(vm, "meta_l")
    release(vm, "meta_l")
    check("another window chosen: full screen is left", not is_full() and focus_title(vm) != "Full", str(focus_title(vm)))
    tap(vm, "meta_l", "tab")
    press(vm, "f")
    time.sleep(0.8)
    check("full screen again", is_full())
    tap(vm, "meta_l")
    check("Leader alone still leaves it", not is_full())
    vm.sh(f"gtest inj close {window_id(vm, 'Full')}", ok=True)
    vm.wait_no_window("Full")


def shields(vm):
    refused = inject(vm, (125, 1), (15, 1), (15, 0))
    check("injected keys open it on the desktop", not refused and state(vm)["panel"] == 1, str(refused))
    inject(vm, (125, 0))
    check("and their release closes it", state(vm)["active"] == 0)

    open_switcher(vm, "meta_l")
    spawn(vm, "prompt", "303030", "trusted")
    check("a trusted prompt closes it", state(vm)["active"] == 0)
    release(vm, "meta_l")
    s = open_switcher(vm, "meta_l")
    check("not opened under a trusted prompt", s["active"] == 0, str(s))
    release(vm, "meta_l")
    vm.sh(f"gtest inj close {window_id(vm, 'prompt')}")


def lock(vm):
    """Last: the desktop stays locked."""
    s = open_switcher(vm, "meta_l")
    check("open before the lock", s["panel"] == 1, str(s))
    vm.sh("session lock")
    time.sleep(0.5)
    check("the lock closes it", state(vm)["active"] == 0)
    release(vm, "meta_l")
    s = open_switcher(vm, "meta_l")
    check("not opened on the lock screen", s["active"] == 0, str(s))
    release(vm, "meta_l")
    inject(vm, (125, 1), (15, 1), (15, 0))
    check("nor by injected keys", state(vm)["active"] == 0)


def many(vm):
    vm.sh("winmany hold 56 120 80 &")
    time.sleep(3)
    total = len(vm.windows())
    before = vm.meminfo()["MemUsed"]
    s = open_switcher(vm, "meta_l")
    check("more than 50 windows are all listed", s["count"] == total and total > 50, f"{s['count']} of {total}")
    check("only the visible rows have cells", 0 < len(s["cells"]) <= 18, str(len(s["cells"])))
    vm.screendump("many")
    keys(vm, ("shift", True))
    press(vm, "tab")
    press(vm, "tab")
    keys(vm, ("shift", False))
    time.sleep(0.5)
    s = state(vm)
    check("from the first to the last: scrolled to it", s["selected"] in s["cells"], str(s["selected"]))
    for _ in range(3):
        vm.qmp_cmd("input-send-event", events=[{"type": "btn", "data": {"down": True, "button": "wheel-up"}}])
        vm.qmp_cmd("input-send-event", events=[{"type": "btn", "data": {"down": False, "button": "wheel-up"}}])
        time.sleep(0.2)
    s = state(vm)
    check("the wheel scrolls and the choice stays in view", s["selected"] in s["cells"], str(s["selected"]))
    press(vm, "esc")
    release(vm, "meta_l")
    for _ in range(5):
        open_switcher(vm, "meta_l")
        press(vm, "esc")
        release(vm, "meta_l")
    after = vm.meminfo()["MemUsed"]
    check("closed, it holds no memory", after - before < 512, f"{before} kB before, {after} kB after")
    vm.note(f"memory {before} kB before, {after} kB after 6 openings")


def run(vm):
    vm.need_hooks()
    vm.sign_in()
    ids = basics(vm)
    minimized_and_closing(vm, ids)
    privacy(vm)
    full_screen(vm)
    shields(vm)
    many(vm)
    lock(vm)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--dir", help="where the disk and the screenshots go (default: a temporary folder)")
    parser.add_argument("build")
    args = parser.parse_args()
    out = Path(args.dir or tempfile.mkdtemp(prefix="window-switcher-test-"))
    out.mkdir(parents=True, exist_ok=True)
    vm = Vm(str(out), kernel=str(Path(args.build) / "c3os.elf"), name="switcher")
    vm.disk_mb = 256
    try:
        vm.boot(fresh_disk=True, timeout=90)
        run(vm)
    finally:
        vm.stop()
        vm.cleanup()
        for disk in out.glob("switcher*.img"):
            disk.unlink()
    for note in vm.notes:
        print("note", note)
    print(f"window-switcher-test: {len(failed)} failed")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
