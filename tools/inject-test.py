#!/usr/bin/env python3
"""Test of injected input, trusted windows and screenshots in QEMU (sdk/include/win.h).

usage: tools/inject-test.py [build directory] [--normal] [--log file]
       (default build directory: build-inject-test)

The default run needs the TEST image, which is the only one that has the `gtest inj ...` commands:

    make SOC=qemu-virt BUILD=build-inject-test SOC_CFLAGS=-DINPUT_INJECT_TEST

It boots with a display, a keyboard and a tablet and no network, logs in on the serial console and drives
the display server from two sides: REAL input goes through the QMP socket (`input-send-event`, which
arrives through the virtio input devices), INJECTED input through `gtest inj`, which calls win_inject().
Test windows (`gtest inj win`) print every event they get with its mods byte, and `gtest inj shot` reports
what a screenshot shows. The run ends with a real click on Restart and one on Shut Down.

--normal   check a NORMAL image instead (build directory of a plain `make`): the desktop starts, a real
           click and real typing reach GUI apps, and the image has no test command (`gtest inj` is not
           understood).
--log      write everything the serial console printed to this file.

Every wait has a limit: a command without a prompt, a QEMU that does not answer, or no finished check for
STALL_S seconds ends the run as FAILED.

Uses no network and no ports. The disk image is a fresh file in the build directory, removed at the end."""
import json
import math
import os
import re
import select
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time

argv = sys.argv[1:]
log = None
if "--log" in argv:
    i = argv.index("--log")
    log = argv[i + 1]
    del argv[i:i + 2]
normal = "--normal" in argv
args = [a for a in argv if not a.startswith("--")]
build = args[0] if args else "build-inject-test"

SCREEN_W, SCREEN_H = 800, 600
BOOT_BANNER = "[boot] reset reason:"                # printed once per boot
FAULT_MARKS = ("*** EXCEPTION", "task killed", "stack overflow", "has not yielded", "[crash]", "WATCHDOG")
INJECTED = 0x80                                     # WIN_EV_INJECTED
EV_CHAR, EV_KEY, EV_MOVE, EV_DOWN, EV_UP, EV_SCROLL, EV_CLOSE, EV_FOCUS = 1, 2, 3, 4, 5, 6, 7, 8
KEY_ENTER, KEY_LEFTCTRL, KEY_A, KEY_LEFTSHIFT, KEY_C = 28, 29, 30, 42, 46      # Linux evdev codes
SEEN_W, SEEN_H = 198, 119                           # what shows of the client color: the frame's border lies over
                                                    # the first and last column and the last row


def metric(name):
    """A number from sdk/include/uitheme.h, so that the test follows the theme."""
    here = os.path.dirname(os.path.abspath(__file__))
    with open(os.path.join(here, "..", "sdk", "include", "uitheme.h")) as f:
        return int(re.search(r"#define\s+" + name + r"\s+(\d+)", f.read()).group(1))


BAR_H, TITLE_H, ITEM_H = metric("UI_BAR_H"), metric("UI_TITLE_H"), metric("UI_ITEM_H")
TB_X, TB_DOT = metric("UI_TB_X"), metric("UI_TB_DOT")
BLANK_FRAME = 200 * (120 + TITLE_H)                 # a test window's frame: client 200x120 plus the title bar
POWER = (SCREEN_W - BAR_H // 2, BAR_H // 2)                     # the power cell at the right end of the top bar
QUICK_POWER = (779, 131)                                    # the power button of the quick controls panel
RESTART = (SCREEN_W - 100, BAR_H + 2 + ITEM_H // 2)             # the items of its menu
SHUTDOWN = (SCREEN_W - 100, BAR_H + 2 + ITEM_H + ITEM_H // 2)
# "... anyway" in the panel that lists the apps still open (gui/ending.c): at the bottom middle of the screen
ANYWAY = (SCREEN_W // 2 + 112, SCREEN_H - 34)

work = tempfile.mkdtemp(prefix="c3os-inject-test-")
qmp_path = os.path.join(work, "qmp")
disk = os.path.join(build, "inject-test-disk.img")
with open(disk, "wb") as f:
    f.truncate(64 << 20)
qemu = subprocess.Popen(
    ["qemu-system-aarch64", "-M", "virt,gic-version=2", "-cpu", "cortex-a57", "-smp", os.environ.get("QEMU_SMP", "2"), "-m", "128M",
     "-kernel", os.path.join(build, "c3os.elf"), "-device", "ramfb", "-device", "virtio-keyboard-device",
     "-device", "virtio-tablet-device", "-global", "virtio-mmio.force-legacy=false",
     "-drive", f"file={disk},if=none,format=raw,id=hd0", "-device", "virtio-blk-device,drive=hd0",
     "-nic", "none", "-device", "virtio-rng-device", "-qmp", f"unix:{qmp_path},server=on,wait=off",
     "-display", "none", "-serial", "stdio", "-monitor", "none"],
    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
out = bytearray()


def reader():
    while True:
        data = qemu.stdout.read1(4096)
        if not data:
            break
        out.extend(data)


threading.Thread(target=reader, daemon=True).start()


class Stuck(Exception):
    """The machine stopped answering: the run cannot go on."""


STALL_S = 240                                       # no finished check for this long: something hangs


def stalled(signum, frame):                         # also interrupts a blocked read or write
    raise Stuck(f"no check finished within {STALL_S} s")


signal.signal(signal.SIGALRM, stalled)


def text_from(start=0):
    return out[start:].decode(errors="replace")


def wait_for(text, seconds, start=0):
    end = time.time() + seconds
    while time.time() < end:
        if text.encode() in out[start:]:
            return True
        time.sleep(0.05)
    return False


def send(text):
    if not select.select([], [qemu.stdin], [], 10)[1]:
        raise Stuck(f"QEMU does not take console input: {text!r}")
    qemu.stdin.write(text.encode())
    qemu.stdin.flush()


def run(cmd, seconds=20):
    """Type a command and return what was printed up to the next prompt."""
    time.sleep(0.15)                                # let the test windows finish printing first
    start = len(out)
    send(cmd + "\r")
    end = time.time() + seconds
    while time.time() < end:
        text = text_from(start)
        if "@meoos" in text and text.rstrip().endswith(("#", "$")):     # root's shell, or the signed-in user's
            return text
        time.sleep(0.03)
    text = text_from(start)
    if "@meoos" not in text:                         # not even a prompt behind other output
        raise Stuck(f"no prompt within {seconds} s after {cmd!r}")
    return text


def number(pattern, text, default=None):
    m = re.search(pattern, text)
    return int(m.group(1)) if m else default


# ---- real input: QMP -> virtio keyboard and tablet -> the display server's device path ----
qmp_file = None


def qmp(command, **arguments):
    global qmp_file
    if qmp_file is None:
        s = socket.socket(socket.AF_UNIX)
        s.settimeout(10)                            # for the connect, every read and every write
        s.connect(qmp_path)
        qmp_file = s.makefile("rw")
        qmp_file.readline()
        qmp_file.write(json.dumps({"execute": "qmp_capabilities"}) + "\n")
        qmp_file.flush()
        qmp_file.readline()
    qmp_file.write(json.dumps({"execute": command, "arguments": arguments}) + "\n")
    qmp_file.flush()
    while True:
        line = qmp_file.readline()
        if not line or '"return"' in line or '"error"' in line:
            return line


def real(*events):
    try:
        qmp("input-send-event", events=list(events))
    except OSError as e:                            # QEMU has gone (the click that shuts the machine down)
        try:
            qemu.wait(2)
        except subprocess.TimeoutExpired:           # still running: it did not answer
            raise Stuck(f"no answer from QEMU's control socket: {e}")
    time.sleep(0.08)


def real_move(x, y):
    # the display server computes value * size / 32768: round up so that it lands on the pixel asked for
    real({"type": "abs", "data": {"axis": "x", "value": math.ceil(x * 32768 / SCREEN_W)}},
         {"type": "abs", "data": {"axis": "y", "value": math.ceil(y * 32768 / SCREEN_H)}})


def real_button(down, button="left"):
    real({"type": "btn", "data": {"down": down, "button": button}})


def real_click(x, y):
    real_move(x, y)
    real_button(True)
    real_button(False)


def real_key(qcode, down=None):
    for d in ((True, False) if down is None else (down,)):
        real({"type": "key", "data": {"down": d, "key": {"type": "qcode", "data": qcode}}})


def real_scroll_up():
    real_button(True, "wheel-up")
    real_button(False, "wheel-up")


# ---- injected input and the test windows: `gtest inj` ----
def inj(what):
    """Inject one event; returns what win_inject() returned."""
    return number(r"inj r=(-?\d+)", run("gtest inj " + what))


def inj_click(x, y):
    return [inj(f"ptr {x} {y}"), inj("btn 1 1"), inj("btn 1 0")]


def dropped():
    return number(r"dropped=(\d+)", run("gtest inj dropped"))


EVENT = re.compile(r"ev (\w+) t=(\d+) m=([0-9a-f]{2}) b=(\d+) d=(\d+) x=(-?\d+) y=(-?\d+) k=([0-9a-f]+) c=([0-9a-f]+)")


def events(start, name=None, kind=None):
    """Events the test windows printed since `start` as dicts, optionally of one window and one type."""
    time.sleep(0.25)
    found = []
    for m in EVENT.finditer(text_from(start)):
        e = {"win": m.group(1), "t": int(m.group(2)), "m": int(m.group(3), 16), "b": int(m.group(4)), "d": int(m.group(5)),
             "x": int(m.group(6)), "y": int(m.group(7)), "k": int(m.group(8), 16), "c": int(m.group(9), 16)}
        if (name is None or e["win"] == name) and (kind is None or e["t"] == kind):
            found.append(e)
    return found


def window(name, color, mode=""):
    """Start a test window in the background; returns (id, what it printed while starting)."""
    start = len(out)
    run(f"gtest inj win {name} {color} {mode} &")
    wait_for(f"win {name} id=", 5, start)
    time.sleep(0.3)
    t = text_from(start)
    return number(rf"win {name} id=(\d+)", t), t


def shot(color=None, remote=False):
    """A screenshot as the guest sees it: result, blank pixel count, and the pixels of one color (count, box)."""
    t = run("gtest inj shot" + (" remote" if remote else "") + (" " + color if color else ""))
    m = re.search(r"shot r=(-?\d+) remote=\d sum=([0-9a-f]+) blank=(\d+) of (\d+)(?: color=\w+ n=(\d+) box=(-?\d+),(-?\d+),(-?\d+),(-?\d+))?", t)
    if not m:
        return {"r": None, "text": t}
    s = {"r": int(m.group(1)), "sum": m.group(2), "blank": int(m.group(3)), "all": int(m.group(4)), "text": t}
    if m.group(5) is not None:
        s["n"] = int(m.group(5))
        s["box"] = tuple(int(m.group(i)) for i in range(6, 10))
    return s


failed = 0


def check(name, ok, detail=""):
    global failed
    signal.alarm(STALL_S)
    detail = str(detail)
    print(("ok   " if ok else "FAIL ") + name + (("\n     " + detail.strip().replace("\n", "\n     ")) if not ok and detail else ""))
    failed += 0 if ok else 1


def boot_and_login(banners=1):
    start = max(0, len(out) - 200)
    ok = wait_for("login:", 40, start if banners > 1 else 0)
    send("root\r")
    return ok and wait_for("root@meoos", 10, start if banners > 1 else 0)


def sign_in():
    """The system boots to the first-start screen: make an account and bring up its empty desktop for the tests."""
    ok = wait_for("[gui] ", 10) and b"display, " in out
    run("useradd tester")
    t = run("session login tester -n")
    # only the signed-in user's programs may inject input or capture the screen (sbx_remote_allowed)
    t += run("su tester")
    return ok and "session:" not in t


def flags_ok(evs, want_injected):
    return bool(evs) and all(bool(e["m"] & INJECTED) == want_injected for e in evs)


def test_image():
    check("boot and login", boot_and_login(), text_from()[-400:])
    check("the display server started and root is signed in", sign_in(), text_from()[-400:])
    time.sleep(0.5)
    t = run("gtest inj dropped")
    check("this is the test image (gtest inj exists)", "dropped=" in t, t)
    base = dropped()
    count = [base]

    def drops(name, expected):
        """The counter moved by exactly `expected` since the last look, and never backwards."""
        now = dropped()
        check(f"{name}: win_inject_dropped() +{expected}", now is not None and now - count[-1] == expected, f"was {count[-1]}, now {now}")
        count.append(now if now is not None else count[-1])

    # ---- the entry point: permission and validation ----
    # The hooks are the sandbox's (kernel/sandbox.c). The switch and the session are what they really read;
    # "notsystem" makes them judge the caller as a sandboxed app.
    run("settings set privacy.remote_dev 0")
    check("the permission hook refuses (remote development switched off): WIN_INJ_DENIED", inj(f"key {KEY_A} 1") == -2)
    check("... and no screenshot either: WIN_SHOT_DENIED", shot()["r"] == -2 and shot(remote=True)["r"] == -2)
    run("settings set privacy.remote_dev 1")
    check("switched on again, the screen can be captured", shot()["r"] == 0)
    run("gtest inj session 0")
    check("nobody signed in: no screenshot: WIN_SHOT_DENIED", shot()["r"] == -2)
    run("gtest inj session 1")
    run("gtest inj notsystem 1")
    check("an app of another maker gets no screenshot, even with a grant: WIN_SHOT_DENIED", shot()["r"] == -2)
    check("... and cannot inject: WIN_INJ_DENIED", inj(f"key {KEY_A} 1") == -2)
    run("gtest inj notsystem 0")
    check("the system gets a screenshot again", shot()["r"] == 0)
    bad = {"type 0": "raw 0 0 0 0 0", "unknown type": "raw 9 0 0 0 0", "x past the screen": f"ptr {SCREEN_W} 10",
           "negative y": "ptr 5 -1", "button 4": "btn 4 1", "button 0": "btn 0 1", "key code 0": "key 0 1",
           "key code 256": "key 256 1", "down = 2": f"key {KEY_A} 2", "scroll 0": "scroll 0", "scroll 101": "scroll 101",
           "NULL": "null"}
    results = {k: inj(v) for k, v in bad.items()}
    check("bad input is refused: WIN_INJ_BAD", all(r == -4 for r in results.values()), results)
    drops("refused calls drop nothing", 0)

    # ---- the flag: every event type, injected and real ----
    a_id, t = window("A", "01fe02")
    box = shot("01fe02").get("box")
    check("test window A is on screen", a_id is not None and box is not None and (box[2] - box[0] + 1, box[3] - box[1] + 1) == (SEEN_W, SEEN_H), t + str(box))
    ax, ay = box[0] - 1, box[1]                     # screen position of A's client area
    cx, cy = ax + 100, ay + 60

    start = len(out)
    r = [inj(f"ptr {cx} {cy}")]
    moves = events(start, "A", EV_MOVE)
    check("injected pointer move: MOUSE_MOVE with the flag, at the pixel asked for",
          r == [0] and flags_ok(moves, True) and (moves[-1]["x"], moves[-1]["y"]) == (100, 60), moves)
    start = len(out)
    r = [inj("btn 1 1"), inj("btn 1 0")]
    ev = events(start, "A")
    check("injected button: MOUSE_DOWN and MOUSE_UP with the flag",
          r == [0, 0] and [e["t"] for e in ev] == [EV_DOWN, EV_UP] and flags_ok(ev, True) and ev[0]["b"] == 1, ev)
    start = len(out)
    r = [inj("scroll 2"), inj("scroll -3")]
    ev = events(start, "A")
    check("injected scroll: SCROLL with the flag", r == [0, 0] and [(e["t"], e["y"]) for e in ev] == [(EV_SCROLL, 2), (EV_SCROLL, -3)] and flags_ok(ev, True), ev)
    start = len(out)
    r = [inj(f"key {KEY_A} 1"), inj(f"key {KEY_A} 0")]
    ev = events(start, "A")
    check("injected key 'a': CHAR with the flag", r == [0, 0] and [(e["t"], e["c"]) for e in ev] == [(EV_CHAR, 0x61)] and flags_ok(ev, True), ev)
    start = len(out)
    r = [inj(f"key {KEY_ENTER} 1"), inj(f"key {KEY_ENTER} 0")]
    ev = events(start, "A")
    check("injected Enter: KEY down and up with the flag", r == [0, 0] and [(e["t"], e["d"]) for e in ev] == [(EV_KEY, 1), (EV_KEY, 0)] and flags_ok(ev, True), ev)
    start = len(out)
    inj(f"key {KEY_LEFTCTRL} 1")
    inj(f"key {KEY_C} 1")
    real_key("x")                                   # the injected Ctrl must not turn real typing into Ctrl+X
    inj(f"key {KEY_C} 0")
    inj(f"key {KEY_LEFTCTRL} 0")
    ev = events(start, "A")
    ctrl_c = [e for e in ev if e["t"] == EV_KEY and e["k"] == 0x63 and e["d"] == 1]
    real_x = [e for e in ev if e["t"] == EV_CHAR and e["c"] == 0x78]
    check("injected Ctrl+C: the flag and the modifier bit share the byte (mods = 0x82)", len(ctrl_c) == 1 and ctrl_c[0]["m"] == 0x82, ev)
    check("a real key typed while Ctrl is injected stays a plain, unflagged character", len(real_x) == 1 and real_x[0]["m"] == 0, ev)
    time.sleep(0.8)
    start = len(out)
    inj(f"key {KEY_A} 1")
    time.sleep(1.2)                                 # longer than the repeat delay
    inj(f"key {KEY_A} 0")
    ev = events(start, "A", EV_CHAR)
    check("an injected key that stays down does not auto-repeat", len(ev) == 1, ev)

    start = len(out)
    real_move(cx + 7, cy + 5)
    moves = events(start, "A", EV_MOVE)
    check("real pointer move: no flag", flags_ok(moves, False) and (moves[-1]["x"], moves[-1]["y"]) == (107, 65), moves)
    start = len(out)
    real_button(True)
    real_button(False)
    ev = events(start, "A")
    check("real button: no flag", [e["t"] for e in ev] == [EV_DOWN, EV_UP] and flags_ok(ev, False), ev)
    start = len(out)
    real_scroll_up()
    ev = events(start, "A", EV_SCROLL)
    check("real scroll: no flag", len(ev) >= 1 and flags_ok(ev, False), ev)
    start = len(out)
    real_key("b")
    real_key("ret")
    ev = events(start, "A")
    check("real keys: CHAR and KEY without the flag",
          [(e["t"], e["d"]) for e in ev] == [(EV_CHAR, 0), (EV_KEY, 1), (EV_KEY, 0)] and flags_ok(ev, False) and ev[0]["c"] == 0x62, ev)

    close_x, close_y = ax + TB_X + TB_DOT // 2, ay - TITLE_H // 2       # A's close button
    start = len(out)
    inj_click(close_x, close_y)
    ev = events(start, "A", EV_CLOSE)
    check("injected click on the close button: CLOSE with the flag", len(ev) == 1 and flags_ok(ev, True), events(start))
    start = len(out)
    real_click(close_x, close_y)
    ev = events(start, "A", EV_CLOSE)
    check("real click on the close button: CLOSE without the flag", len(ev) == 1 and flags_ok(ev, False), events(start))

    start = len(out)
    b_id, t = window("B", "fe01fd")                 # takes the focus; it overlaps A but not A's top left corner
    ev = events(start, None, EV_FOCUS)
    # sorted: the two lines come from two programs, and either may print first
    check("a new window takes the focus; those FOCUS events are not flagged",
          sorted((e["win"], e["d"]) for e in ev) == [("A", 0), ("B", 1)] and flags_ok(ev, False), ev)
    start = len(out)
    inj_click(ax + 5, ay + 5)
    ev = events(start, None, EV_FOCUS)
    check("injected click on A: both FOCUS events carry the flag", sorted((e["win"], e["d"]) for e in ev) == [("A", 1), ("B", 0)] and flags_ok(ev, True), ev)
    bbox = shot("fe01fd")
    start = len(out)
    real_click(bbox["box"][2] - 5, bbox["box"][3] - 5)      # B's bottom right corner
    ev = events(start, None, EV_FOCUS)
    check("real click on B: FOCUS events without the flag", sorted((e["win"], e["d"]) for e in ev) == [("A", 0), ("B", 1)] and flags_ok(ev, False), ev)
    drops("nothing was dropped so far", 0)

    # ---- the middle button: B has the focus and lies over A, whose top left part is free ----
    ax_b = shot("fe01fd")["box"]
    real_move(ax + 20, ay + 20)
    seen_b = shot("fe01fd").get("n")
    for label, press, injected in (("real", lambda d: real_button(d, "middle"), False),
                                   ("injected", lambda d: inj(f"btn 3 {int(d)}"), True)):
        start = len(out)
        press(True)
        press(False)
        ev = [e for e in events(start) if e["t"] != EV_MOVE]
        check(f"{label} middle button on the window without focus: DOWN and UP with button 3, position and mark; no FOCUS",
              [(e["win"], e["t"], e["b"], e["x"], e["y"]) for e in ev] == [("A", EV_DOWN, 3, 20, 20), ("A", EV_UP, 3, 20, 20)]
              and flags_ok(ev, injected), events(start))
    check("... and it raised nothing", shot("fe01fd").get("n") == seen_b)
    start = len(out)
    real_button(True, "middle")
    real_move(ax_b[2] - 5, ax_b[3] - 5)             # over B
    real_button(False, "middle")
    ev = [e for e in events(start) if e["t"] in (EV_DOWN, EV_UP)]
    check("the release goes to the window that got the press", [(e["win"], e["t"], e["b"]) for e in ev] == [("A", EV_DOWN, 3), ("A", EV_UP, 3)], events(start))
    real_move(ax + 20, ay - TITLE_H // 2)
    start = len(out)
    real_button(True, "middle")
    real_button(False, "middle")
    check("middle button on a title bar: nothing", not events(start), events(start))
    real_move(ax + 20, ay + 20)
    real_key("meta_l", True)
    real_button(True)                               # Leader and the left button: the window is being dragged
    start = len(out)
    real_button(True, "middle")
    real_button(False, "middle")
    ev = [e for e in events(start) if e["t"] in (EV_DOWN, EV_UP, EV_FOCUS)]
    check("middle button while a window is dragged: nothing", not ev, events(start))
    real_button(False)
    real_key("meta_l", False)
    real_click(ax_b[2] - 5, ax_b[3] - 5)            # B back on top, as before
    drops("middle button", 0)

    # ---- trusted windows ----
    check("win_set_trusted: not the owner -> WIN_ERR_PERM", f"trust {a_id} r=-2" in run(f"gtest inj trust {a_id}"))
    check("win_set_trusted: no such window -> -1", "trust 9999 r=-1" in run("gtest inj trust 9999"))
    t = run("gtest inj owntrust 1")
    check("win_set_trusted: the owner, but not a system process -> WIN_ERR_PERM", "owntrust notsystem=1 r=-2" in t, t)
    start = len(out)
    t_id, t = window("T", "02fdfe", "trusted")
    check("win_set_trusted: a system process marks its own window", "win T trusted r=0" in t, t)
    ev = events(start, "T", EV_FOCUS)
    check("the trusted window has the focus", [e["d"] for e in ev] == [1], ev)
    tshot = shot("02fdfe")
    full = tshot.get("n", 0)
    tx, ty = tshot["box"][0] - 1, tshot["box"][1]
    check("the trusted window is on top (nothing covers it)", full > SEEN_W * SEEN_H - 100, tshot)  # less the rounded corners

    def t_whole():
        """Nothing covers the trusted window. The few blended pixels of its rounded bottom corners are not counted
        exactly: they take a little of what lies under them."""
        s = shot("02fdfe")
        return s.get("box") == tshot["box"] and full - s.get("n", 0) <= 64

    start = len(out)
    b_before = shot("fe01fd")["n"]
    real_click(ax + 5, ay + 5)                      # raise the ordinary window A with a real click
    ev = events(start, "A", EV_FOCUS)
    b_after = shot("fe01fd")["n"]
    check("a real click raises ordinary window A (it covers part of B; the focus stays with the trusted window)", not ev and b_after < b_before, f"{ev} B visible {b_before} -> {b_after}")
    check("... and A stays below the trusted window", t_whole())
    c_id, t = window("C", "fcfc04")                 # the next cascade position: overlaps T
    cshot = shot("fcfc04")
    check("a new ordinary window appears below the trusted window", t_whole() and 0 < cshot.get("n", 0) < full, cshot)
    start = len(out)
    real_move(ax + 100, ay - TITLE_H // 2)          # drag A by its title bar until it lies across T, and back
    real_button(True)
    for step in range(1, 9):                        # ends 60 pixels left of and 40 above T: partly under it
        real_move(ax + 100 + (tx - 60 - ax) * step // 8, ay - TITLE_H // 2 + (ty - 40 - ay) * step // 8)
    moved = shot("01fe02")
    check("an ordinary window dragged across the trusted window stays below it",
          t_whole() and moved.get("box", (0,))[0] - 1 != ax and 0 < moved.get("n", 0) < full, moved)
    real_move(ax + 100, ay - TITLE_H // 2)
    real_button(False)
    back = shot("01fe02").get("box", (0, 0))
    check("... and is back where it was", (back[0] - 1, back[1]) == (ax, ay), back)
    drops("no drops while arranging windows", 0)

    start = len(out)
    r = inj(f"ptr {tx + 100} {ty + 60}")
    check("injected pointer move onto the trusted window: accepted by win_inject (0), then dropped", r == 0 and not events(start, "T"), events(start))
    drops("move onto a trusted window", 1)
    start = len(out)
    real_move(tx + 100, ty + 60)
    ev = events(start, "T", EV_MOVE)
    check("a real pointer move reaches the trusted window, unflagged", flags_ok(ev, False), events(start))
    start = len(out)
    r = [inj("btn 1 1"), inj("btn 1 0"), inj("btn 2 1"), inj("btn 2 0"), inj("btn 3 1"), inj("btn 3 0"), inj("scroll 1")]
    check("injected buttons and scroll over the trusted window: nothing arrives anywhere, no focus change", r == [0] * 7 and not events(start), events(start))
    drops("buttons and scroll over a trusted window", 7)
    start = len(out)
    real_button(True)
    real_button(False)
    real_scroll_up()
    ev = events(start, "T")
    check("real button and scroll reach the trusted window, unflagged",
          [e["t"] for e in ev if e["t"] != EV_FOCUS][:3] == [EV_DOWN, EV_UP, EV_SCROLL] and flags_ok(ev, False), events(start))
    start = len(out)
    r = [inj(f"key {KEY_A} 1"), inj(f"key {KEY_A} 0")]
    check("injected keys while the trusted window has the focus: dropped", r == [0, 0] and not events(start), events(start))
    drops("keys, trusted window focused", 2)
    start = len(out)
    real_key("t")
    ev = events(start, "T", EV_CHAR)
    check("a real key reaches the focused trusted window, unflagged", len(ev) == 1 and flags_ok(ev, False), events(start))

    start = len(out)
    real_click(ax + 5, ay + 5)                      # a click on ordinary window A; T stays on screen
    check("a click on an ordinary window does not take the focus from the trusted one", not events(start, "A", EV_FOCUS), events(start))
    start = len(out)
    r = [inj(f"key {KEY_A} 1"), inj(f"key {KEY_A} 0"), inj(f"key {KEY_ENTER} 1"), inj(f"key {KEY_ENTER} 0")]
    check("injected keys after that click, trusted window on screen: dropped", r == [0] * 4 and not events(start), events(start))
    drops("keys after a click on an ordinary window", 4)
    start = len(out)
    real_key("r")
    ev = events(start, "T", EV_CHAR)
    check("a real key still reaches the trusted window", len(ev) == 1 and flags_ok(ev, False) and not events(start, "A", EV_CHAR), events(start))
    start = len(out)
    r = inj_click(ax + 6, ay + 6)
    ev = events(start, "A")
    check("injected pointer input on an ordinary window still passes while a trusted window is shown",
          r == [0] * 3 and EV_DOWN in [e["t"] for e in ev] and flags_ok(ev, True), events(start))
    drops("pointer on an ordinary window", 0)

    # ---- screenshots ----
    local = shot("02fdfe")
    remote = shot("02fdfe", remote=True)
    check("local screenshot: complete, the trusted window is visible", local["r"] == 0 and full - local["n"] <= 64, local)
    check("remote screenshot: the trusted window's whole frame is one flat block",
          remote["r"] == 0 and remote["n"] == 0 and remote["blank"] - local["blank"] == BLANK_FRAME, f"{remote} local blank {local['blank']}")
    # a few pixels of A show through the rounded corners of the trusted window; a remote picture blanks them too
    seen, far = shot("01fe02").get("n", 0), shot("01fe02", remote=True).get("n", 0)
    check("remote screenshot: ordinary windows are still shown", far > 0 and 0 <= seen - far <= 64, f"local {seen}, remote {far}")
    check("win_screenshot refuses bad arguments: WIN_SHOT_BAD", "shot bad: null=-4 pitch=-4 odd=-4 size=-4 flag=-4" in local["text"], local["text"])
    for attempt in range(3):                        # the clock may tick between the two pictures that are compared
        m = re.search(r"shot small r=0 outside=0 same=(\d+) of (\d+)", shot()["text"])
        if m and m.group(1) == m.group(2):
            break
    check("a smaller buffer with a wider pitch: clipped to the buffer, nothing written outside it", bool(m) and m.group(1) == m.group(2), m.group(0) if m else "no line")
    run("gtest inj session 2")
    locked_remote, locked_local = shot(remote=True), shot("02fdfe")
    check("session not active, remote screenshot: the whole picture is flat", locked_remote["r"] == 0 and locked_remote["blank"] == locked_remote["all"] == SCREEN_W * SCREEN_H, locked_remote)
    check("session not active, local screenshot: unchanged", locked_local["r"] == 0 and locked_local["n"] == local["n"] and locked_local["blank"] == local["blank"], locked_local)
    run("gtest inj session 1")

    # ---- the trusted window goes away ----
    start = len(out)
    run(f"gtest inj close {t_id}")
    check("the trusted window is closed", wait_for("win T gone", 5, start))
    start = len(out)
    r = [inj(f"key {KEY_A} 1"), inj(f"key {KEY_A} 0")]
    ev = events(start, "A", EV_CHAR)
    check("injected keys pass again after the trusted window is closed", r == [0, 0] and len(ev) == 1 and flags_ok(ev, True), events(start))
    drops("after closing the trusted window", 0)

    # ---- a pointer parked by injected input ----
    # The injector's last move leaves the pointer somewhere. A trusted window (a permission prompt) that opens
    # under it must not be answered by a real click made without looking: such a click is dropped, without
    # being counted, until the pointer has really been moved. Ordinary windows are not affected.
    start = len(out)
    p_id, t = window("T", "02fdfe", "trusted")      # find out where a trusted window opens now
    pbox = shot("02fdfe").get("box", (0, 0))
    run(f"gtest inj close {p_id}")
    wait_for("win T gone", 5, start)
    px, py = pbox[0] - 1 + 100, pbox[1] + 60
    r = inj(f"ptr {px} {py}")
    check("injected pointer move onto an ordinary area: accepted", r == 0)
    drops("parking the pointer on an ordinary area", 0)
    start = len(out)
    p_id, t = window("T", "02fdfe", "trusted")
    again = shot("02fdfe").get("box", (0, 0))
    check("a trusted window opens under the parked pointer", "win T trusted r=0" in t and again == pbox, (pbox, again))
    start = len(out)
    real_button(True)
    real_button(False)
    ev = [e for e in events(start) if e["t"] in (EV_DOWN, EV_UP)]
    check("a real click on a trusted window under a parked pointer is dropped (press and release)", not ev, events(start))
    drops("the dropped real click is not counted", 0)
    start = len(out)
    real_move(px + 1, py)
    real_button(True)
    real_button(False)
    ev = events(start, "T")
    check("after a real pointer move the real click reaches the trusted window, unflagged",
          [e["t"] for e in ev if e["t"] in (EV_DOWN, EV_UP)] == [EV_DOWN, EV_UP] and flags_ok(ev, False), events(start))
    start = len(out)
    run(f"gtest inj close {p_id}")
    check("the trusted window is closed again", wait_for("win T gone", 5, start))
    abox = shot("01fe02").get("box", (0, 0))        # window A, ordinary
    r = inj(f"ptr {abox[0] - 1 + 40} {abox[1] + 30}")
    start = len(out)
    real_button(True)
    real_button(False)
    ev = events(start, "A")
    check("a real click on an ordinary window under a parked pointer is accepted at once, unflagged",
          r == 0 and [e["t"] for e in ev if e["t"] in (EV_DOWN, EV_UP)] == [EV_DOWN, EV_UP] and flags_ok(ev, False), events(start))
    drops("parked pointer on an ordinary window", 0)
    real_move(SCREEN_W - 40, SCREEN_H - 40)         # the pointer is the user's again for what follows

    # ---- session state ----
    # At the entry point the sandbox's win_inject_allowed() already refuses while the session is not active
    # (sbx_remote_allowed); what is queued before the state changes is dropped at delivery (lockburst below).
    for state, label in ((2, "locked"), (0, "nobody signed in")):
        run(f"gtest inj session {state}")
        start = len(out)
        r = inj_click(ax + 8, ay + 8) + [inj("scroll 1"), inj(f"key {KEY_A} 1"), inj(f"key {KEY_A} 0")]
        check(f"session {label}: win_inject is refused (WIN_INJ_DENIED) and nothing is delivered", r == [-2] * 6 and not events(start), f"{r} {events(start)}")
        drops(f"session {label}: nothing was queued", 0)
        run("gtest inj session 1")
    start = len(out)
    t = run(f"gtest inj lockburst 40 {KEY_A}")      # 40 events queued, then the session locks before they are handled
    check("40 events are queued just before the session locks", "lockburst ok=40" in t, t)
    time.sleep(0.3)
    drops("events queued before the lock are discarded", 40)
    run("gtest inj session 1")
    time.sleep(0.5)
    check("... and are not replayed after the unlock", not events(start), events(start))
    start = len(out)
    r = [inj(f"key {KEY_A} 1"), inj(f"key {KEY_A} 0")]
    ev = events(start, "A", EV_CHAR)
    check("session active again: injected input passes", r == [0, 0] and len(ev) == 1 and flags_ok(ev, True), events(start))
    t = run(f"gtest inj burst 100 {KEY_LEFTSHIFT}")    # Shift down and up: accepted events that produce nothing
    m = re.search(r"burst ok=(\d+) full=(\d+) other=(\d+)", t)
    ok_n, full_n, other_n = (int(g) for g in m.groups()) if m else (0, 0, 1)
    check("a burst of 100: the queue holds 64, the rest gets WIN_INJ_FULL", ok_n >= 64 and ok_n + full_n == 100 and full_n > 0 and other_n == 0, t)
    time.sleep(0.3)
    drops("a full queue is not a drop by policy", 0)

    # ---- a closed window leaves no typed keys behind ----
    k_id, t = window("K", "0404fb", "deaf")         # it has the focus and never reads its events
    for key in ("p", "a", "s", "s"):
        real_key(key)
    live = number(r"queue live=(\d+)", run("gtest inj queue"))
    start = len(out)
    run(f"gtest inj close {k_id}")
    wait_for("win K gone", 5, start)
    free = number(r"queue live=\d+ free=(\d+)", run("gtest inj queue"))
    check("unread keys sit in the window's queue, and the queue memory is all zero once the window is closed", live and live > 0 and free == 0, f"live {live}, free slots {free}")

    # ---- session and system actions ----
    start = len(out)
    inj("may")
    check("input_may() during an injected event: only lock is allowed", wait_for("[inject-test] may restart=0 shutdown=0 logout=0 lock=1", 3, start), text_from(start))
    drops("three refused actions", 3)
    for name, item in (("Restart", RESTART), ("Shut Down", SHUTDOWN)):
        start = len(out)
        r = inj_click(*POWER) + inj_click(*QUICK_POWER) + inj_click(*item)    # open the power menu and choose the item, all injected
        time.sleep(1.0)
        t = run("echo alive-$((40 + 2))")
        check(f"injected click on {name}: ignored, the machine keeps running",
              r == [0] * 9 and "alive-42" in t and text_from().count(BOOT_BANNER) == 1 and qemu.poll() is None, t)
        drops(f"injected {name}", 1)
    check("win_inject_dropped() never went down", all(b >= a for a, b in zip(count, count[1:])), count)
    marks = [m for m in FAULT_MARKS if m in text_from()]
    check("no fault on the console", not marks, " ".join(marks))

    real_click(*POWER)
    real_click(*QUICK_POWER)
    real_click(*RESTART)
    # the test windows do not close when asked, so the system waits and lists them (docs/ui/lifecycle.md)
    time.sleep(2.5)
    before = dropped()
    r = inj_click(*ANYWAY)
    time.sleep(1.5)
    t = run("echo alive-$((40 + 3))")
    check("injected click on Restart anyway: ignored", r == [0] * 3 and "alive-43" in t and text_from().count(BOOT_BANNER) == 1 and dropped() > before, t)
    real_click(*ANYWAY)
    check("a real click on Restart restarts the machine", wait_for(BOOT_BANNER, 30, len(out) - 1) or text_from().count(BOOT_BANNER) == 2, text_from()[-300:])
    check("it boots again", boot_and_login(2), text_from()[-400:])
    time.sleep(1.5)
    run("session login tester -n")
    run("su tester")
    time.sleep(0.5)
    real_click(*POWER)
    real_click(*QUICK_POWER)
    real_click(*SHUTDOWN)
    try:
        qemu.wait(15)
    except subprocess.TimeoutExpired:
        pass
    check("a real click on Shut Down turns the machine off", qemu.poll() is not None)


def screen_dump(name):
    """The framebuffer as QEMU sees it (a PPM file), as bytes."""
    path = os.path.join(work, name)
    qmp("screendump", filename=path)
    time.sleep(0.3)
    with open(path, "rb") as f:
        data = f.read()
    return data[len(data) - SCREEN_W * SCREEN_H * 3:]


def changed_rows(a, b, top):
    """Rows below `top` in which two dumps differ."""
    row = SCREEN_W * 3
    return [y for y in range(top, SCREEN_H) if a[y * row:(y + 1) * row] != b[y * row:(y + 1) * row]]


def normal_image():
    check("boot and login", boot_and_login(), text_from()[-400:])
    check("the display server started and root is signed in", sign_in(), text_from()[-400:])
    time.sleep(0.5)
    t = run("gtest inj dropped")                    # a normal image does not know "inj"
    check("no test command: `gtest inj dropped` prints no counter", "dropped=" not in t and "sage" in t, t)
    start = len(out)
    run("gtest &")                                  # the smoke-test window: it prints every click
    time.sleep(1.5)
    real_click(SCREEN_W // 2, SCREEN_H // 2)
    check("a real click reaches a GUI app (gtest prints it)", wait_for("click ", 3, start), text_from(start))
    run("hellogui &")
    time.sleep(1.5)
    check("hellogui runs", "hellogui" in run("ps").split("ps", 1)[-1])
    real_move(SCREEN_W - 40, SCREEN_H - 40)         # park the pointer away from the windows
    real_key("tab")                                 # the keyboard focus goes to the first control, the text field
    time.sleep(0.5)
    before = screen_dump("before.ppm")
    for key in ("z", "z", "z"):
        real_key(key)
    time.sleep(0.5)
    after = screen_dump("after.ppm")
    rows = changed_rows(before, after, BAR_H)
    check("real typing changes what hellogui shows (a few rows: its text field)", 0 < len(rows) < 60, f"{len(rows)} rows differ: {rows[:3]}")
    t = run("echo still-$((40 + 2))")
    check("the shell still answers", "still-42" in t, t)
    check("no restart", text_from().count(BOOT_BANNER) == 1)
    marks = [m for m in FAULT_MARKS if m in text_from()]
    check("no fault on the console", not marks, " ".join(marks))


try:
    signal.alarm(STALL_S)
    normal_image() if normal else test_image()
except (Stuck, OSError) as e:
    check("the test ran to its end", False, f"{e}\n{text_from()[-600:]}")
finally:
    signal.alarm(0)
    if qemu.poll() is None:
        qemu.kill()
    qemu.wait()
    os.remove(disk)
    shutil.rmtree(work, ignore_errors=True)
    if log:
        with open(log, "wb") as f:
            f.write(out)

print("FAILED: %d check(s)" % failed if failed else "all checks passed")
sys.exit(1 if failed else 0)
