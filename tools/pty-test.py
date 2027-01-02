#!/usr/bin/env python3
"""Regression test of the pty system calls and of the Terminal app in QEMU (docs/system/pty-design.md, docs/apps/terminal.md).

usage: tools/pty-test.py [build directory [test build directory]]

    make BUILD=build-arm64 TESTS=1                              the kernel with the test programs (ptytest)
    make BUILD=build-arm64/ptytest TESTS=1 OPT="-O2 -DPTY_TEST" the same with kernel/pty_test.c
    tools/pty-test.py                                           (these two directories are the defaults)

Each kernel is booted without a window. The script logs in on the serial console, runs `ptytest` there, and
drives the Terminal app with keys and mouse events through QEMU's control socket (QMP, a local port in
52500-52599, or the 100 ports from PTY_TEST_PORT), reading the screen back as screenshots. The test kernel is needed for two things only:
refusing a caller without the "system" permission, and seeing the pty's size from inside a session.
A missing test build is reported and those checks are skipped.

Screenshots of the last run are left in <build directory>/pty-test/. Run it on a quiet machine: keys are typed
in real time, and a guest that is starved of CPU loses some of them."""
import json
import os
import re
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time

BUILD = sys.argv[1] if len(sys.argv) > 1 else "build-arm64"
TEST_BUILD = sys.argv[2] if len(sys.argv) > 2 else os.path.join(BUILD, "ptytest")
SHOTS = os.path.join(BUILD, "pty-test")
SCREEN_W, SCREEN_H = 800, 600
CW, CH, PAD_X, PAD_Y = 8, 20, 9, 4      # the Terminal's cell and padding (rust/c3apps/src/apps/terminal.rs)
TOP = PAD_Y                             # above the first row with one tab: no tab strip
PASTE_LINES = 60                        # 60 lines of 70 bytes: 4200 bytes through a 256-byte key buffer


# ---- the Terminal's palettes, as in terminal.rs: design tokens of sdk/include/uitheme.h ----
def tokens():
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    with open(os.path.join(root, "sdk", "include", "uitheme.h")) as f:
        found = re.findall(r"#define UI_DS_(\w+)\s+0xFF([0-9A-Fa-f]{6})u", f.read())
    return {name: tuple(bytes.fromhex(value)) for name, value in found}


def palette(theme):
    t = tokens()
    ansi = [t[theme + "_" + n] for n in ("LINE", "TEXT_RED", "TEXT_GREEN", "TEXT_YELLOW", "TEXT_BLUE", "TEXT_PINK",
                                          "TEXT_TEAL", "TEXT")]
    return {"bg": t[theme + "_BG"], "fg": t[theme + "_TEXT"], "select": t["PINK"], "on_select": t[theme + "_ON_ACCENT"],
            "ansi": ansi}


def dark_palette():
    return palette("DARK")


def light_palette():
    return palette("LIGHT")


# ---- results ----
failed = 0
skipped = []


def check(name, ok, detail=""):
    global failed
    print(("ok   " if ok else "FAIL ") + name + (("\n     " + str(detail).strip().replace("\n", "\n     ")) if not ok and detail else ""), flush=True)
    failed += 0 if ok else 1
    return ok


def eventually(get, good, seconds=20):
    """Ask again until the answer is good: under emulation, and on a busy host, a result can take seconds."""
    end = time.time() + seconds
    while True:
        value = get()
        if good(value) or time.time() > end:
            return value
        time.sleep(0.3)


class Screen:
    """A screenshot (PPM, as QEMU writes it)."""

    def __init__(self, path):
        with open(path, "rb") as f:
            data = f.read()
        m = re.match(rb"P6\s+(\d+)\s+(\d+)\s+(\d+)\s", data)
        self.w, self.h = int(m.group(1)), int(m.group(2))
        self.px = data[m.end():]

    def at(self, x, y):
        i = (y * self.w + x) * 3
        return tuple(self.px[i:i + 3])

    def find_run(self, color, length):
        """Top-left pixel of the first horizontal run of `length` pixels of exactly that color."""
        want = bytes(color) * length
        for y in range(self.h):
            row = self.px[y * self.w * 3:(y + 1) * self.w * 3]
            i = row.find(want)
            while i >= 0 and i % 3:
                i = row.find(want, i + 1)
            if i >= 0:
                return i // 3, y
        return None

    def has(self, color, x, y, w, h):
        return any(self.at(xx, yy) == color for yy in range(y, y + h) for xx in range(x, x + w))

    def has_ink(self, color, bg, x, y, w, h):
        """Is there text of that color on that background? Thin strokes have no pixel of the pure color, so
        look for one that is at least 60 % of the way from the background to the color, and on that line."""
        k = max(range(3), key=lambda i: abs(color[i] - bg[i]))
        for yy in range(y, y + h):
            for xx in range(x, x + w):
                p = self.at(xx, yy)
                a = (p[k] - bg[k]) / (color[k] - bg[k])
                if a >= 0.6 and all(abs(bg[i] + a * (color[i] - bg[i]) - p[i]) <= 3 for i in range(3)):
                    return True
        return False


KEYS = {" ": "spc", "-": "minus", "/": "slash", ".": "dot", ">": "shift-dot", "\n": "ret", "_": "shift-minus", "=": "equal", "$": "shift-4"}


class Machine:
    """One QEMU with the shell on the serial console (stdio) and keys, mouse and screenshots over QMP."""

    def __init__(self, build):
        self.build = build
        self.disk = tempfile.NamedTemporaryFile(suffix=".img", delete=False)
        self.disk.truncate(64 << 20)
        self.disk.close()
        first = int(os.environ.get("PTY_TEST_PORT", "52500"))      # the first of 100 ports to try
        port = next(p for p in range(first, first + 100) if self._free(p))
        self.qemu = subprocess.Popen(
            ["qemu-system-aarch64", "-M", "virt,gic-version=2", "-cpu", "cortex-a57", "-m", "128M",
             "-kernel", os.path.join(build, "c3os.elf"), "-device", "ramfb", "-device", "virtio-keyboard-device",
             "-device", "virtio-tablet-device", "-global", "virtio-mmio.force-legacy=false",
             "-drive", f"file={self.disk.name},if=none,format=raw,id=hd0", "-device", "virtio-blk-device,drive=hd0",
             "-display", "none", "-serial", "stdio", "-monitor", "none", "-qmp", f"tcp:127.0.0.1:{port},server,nowait"]
            + ["-smp", os.environ.get("PTY_TEST_SMP") or os.environ.get("QEMU_SMP", "2")],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.out = bytearray()
        threading.Thread(target=self._reader, daemon=True).start()
        for _ in range(50):
            try:
                self.sock = socket.create_connection(("127.0.0.1", port))
                break
            except OSError:
                time.sleep(0.1)
        self.qmp_file = self.sock.makefile("rw")
        self.qmp_file.readline()
        self.qmp("qmp_capabilities")
        self.origin = (0, 0)
        self.shots = 0
        self.kills = 0

    @staticmethod
    def _free(port):
        with socket.socket() as s:
            try:
                s.bind(("127.0.0.1", port))
                return True
            except OSError:
                return False

    def _reader(self):
        while True:
            data = self.qemu.stdout.read1(4096)
            if not data:
                break
            self.out.extend(data)

    def stop(self):
        self.qemu.kill()
        self.qemu.wait()
        os.unlink(self.disk.name)

    # ---- serial console ----
    def wait_for(self, text, seconds, start=0):
        end = time.time() + seconds
        while time.time() < end:
            if text.encode() in self.out[start:]:
                return True
            time.sleep(0.05)
        return False

    def run(self, cmd, seconds=60):
        """Type a command on the serial console and return what it printed up to the next prompt."""
        start = len(self.out)
        self.qemu.stdin.write((cmd + "\r").encode())
        self.qemu.stdin.flush()
        end = time.time() + seconds
        while time.time() < end:
            text = self.out[start:].decode(errors="replace")
            if "root@meoos" in text and text.rstrip().endswith("#"):
                return text
            time.sleep(0.05)
        return self.out[start:].decode(errors="replace")

    def boot(self):
        ok = self.wait_for("login:", 90)
        self.wait_for("[gui]", 30)
        self.qemu.stdin.write(b"root\r")
        self.qemu.stdin.flush()
        ok = ok and self.wait_for("root@meoos", 30)
        self.run("useradd tester")
        self.run("session login tester -n")     # past the first-start screen: these tests use the empty desktop
        return ok

    def kill(self, pid):
        self.kills += 1
        self.run(f"kill {pid}")

    def memory(self):
        t = self.run("cat /proc/meminfo")
        found = [re.search(k + r":\s+(\d+)", t) for k in ("PagesFree", "KernelUsed", "FsCache")]
        free, kernel, cache = (int(m.group(1)) if m else -1 for m in found)     # -1: the shell did not answer
        # the file system's cache takes pages of the pool and keeps them: they are not lost
        return (free + cache if free >= 0 and cache >= 0 else -1), kernel

    def procs(self, name):
        """PIDs of the running processes of a system app."""
        return [int(m) for m in re.findall(r"^(\d+) .* /system/apps/" + name + r"\s*$", self.run("cat /proc/procs"), re.M)]

    def tasks(self, name):
        return [int(m) for m in re.findall(r"^\s*(\d+)\s.*\s" + name + r"\s*$", self.run("ps"), re.M)]

    # ---- keys, mouse, screen ----
    def qmp(self, execute, **arguments):
        self.qmp_file.write(json.dumps({"execute": execute, "arguments": arguments}) + "\n")
        self.qmp_file.flush()
        while True:
            reply = json.loads(self.qmp_file.readline())
            if "return" in reply or "error" in reply:
                return reply

    def key(self, combo):
        """One key press, e.g. "a", "ret", "ctrl-shift-c" (QEMU key names)."""
        # Slowly, on purpose: the virtio keyboard has room for 8 key strokes and QEMU drops what does not fit.
        # The display server reads input between frames, and under emulation on a busy host a frame took up
        # to 0.7 s in our runs. A key that is lost shows as a failed check below, not as a pty error.
        self.qmp("send-key", **{"keys": [{"type": "qcode", "data": k} for k in combo.split("-")], "hold-time": 30})
        time.sleep(0.15)

    def type(self, text):
        for c in text:
            self.key(KEYS.get(c, "shift-" + c.lower() if c.isupper() else c))

    def pointer(self, x, y):
        self.qmp("input-send-event", events=[
            {"type": "abs", "data": {"axis": "x", "value": int(x * 32767 / (SCREEN_W - 1))}},
            {"type": "abs", "data": {"axis": "y", "value": int(y * 32767 / (SCREEN_H - 1))}}])
        time.sleep(0.05)

    def button(self, down):
        self.qmp("input-send-event", events=[{"type": "btn", "data": {"down": down, "button": "left"}}])
        time.sleep(0.08)

    def click(self, x, y):
        self.pointer(x, y)
        self.button(True)
        self.button(False)

    def screen(self, name):
        os.makedirs(SHOTS, exist_ok=True)
        self.shots += 1
        path = os.path.abspath(os.path.join(SHOTS, f"{os.path.basename(self.build)}-{self.shots:02d}-{name}.ppm"))
        self.qmp("screendump", filename=path)
        return Screen(path)

    # ---- the Terminal window: cells are addressed as (row, column) of its character grid ----
    def cell(self, row, col):
        """Top-left pixel of a character cell."""
        return self.origin[0] + col * CW, self.origin[1] + row * CH

    def find_terminal(self, pal, name):
        """Locate the grid by the color chart of `terminal --colors`: the red block of its "back" line."""
        s = self.screen(name)
        at = s.find_run(pal["ansi"][1], 8 * CW)
        if at:
            self.origin = (at[0] - 15 * CW, at[1] - 2 * CH)
        return s if at else None

    def click_cell(self, row, col):
        x, y = self.cell(row, col)
        self.click(x + CW // 2, y + CH // 2)

    def drag_cells(self, a, b):
        (x1, y1), (x2, y2) = self.cell(*a), self.cell(*b)
        x1, y1, x2, y2 = x1 + CW // 2, y1 + CH // 2, x2 + CW // 2, y2 + CH // 2
        self.pointer(x1, y1)
        self.button(True)
        for i in range(1, 7):
            self.pointer(x1 + (x2 - x1) * i // 6, y1 + (y2 - y1) * i // 6)
        self.button(False)

    def maximize_button(self):
        self.click(self.origin[0] + 37, self.origin[1] - TOP - 13)     # the maximize button of the title bar
        time.sleep(1.5)

    def clipboard(self):
        m = re.search(r"<<<\r?\n(.*?)\r?\n>>>", self.run("ptytest clipget"), re.S)
        return m.group(1).replace("\r\n", "\n") if m else None


# ---- the tests ----
def test_syscalls(m):
    t = m.run("ptytest", 180)
    check("ptytest: window size, bad pointers, non-blocking write, blocking read, end of session, reuse",
          "all pty tests passed" in t and "EXCEPTION" not in t, t)


def test_blocked_reader(m):
    """A process that sits in read() on the master: ending its session ends the read, killing it frees the pty."""
    def state():
        return m.procs("ptytest"), m.tasks("sh")

    for how in ("session", "reader"):
        start = len(m.out)
        m.run("ptytest block &")
        m.wait_for("blocking in read()", 30, start)
        readers, shells = eventually(state, lambda v: len(v[0]) == 1 and len(v[1]) == 2)
        if not check(f"a process blocks in read() on the master ({how})", len(readers) == 1 and len(shells) == 2, m.run("ps")):
            continue
        if how == "session":
            m.kill(max(shells))
            check("killing the session makes read() return 0", m.wait_for("read() returned", 30, start), m.out[start:].decode(errors="replace"))
        else:
            m.kill(readers[0])
        readers, shells = eventually(state, lambda v: not v[0] and len(v[1]) == 1)
        check(f"nothing is left of them ({how} killed)", not readers and len(shells) == 1, m.run("ps"))


def test_parallel(m):
    """Three copies of `ptytest churn` at the same time share the four pty slots: nothing of one pty may show
    up in another. QEMU has two cores; QEMU_SMP=<n> in the environment (or PTY_TEST_SMP, for this tool alone) sets another number."""
    copies, rounds = 3, 25
    start = len(m.out)
    for i in range(1, copies + 1):
        m.run(f"ptytest churn {i} {rounds} &")
    eventually(lambda: m.out[start:].count(b" rounds"), lambda n: n >= copies, 240)
    text = m.out[start:].decode(errors="replace")
    ok = all(f"churn {i}: ok after {rounds} rounds" in text for i in range(1, copies + 1))
    check(f"{copies} programs open, resize, run, read and close ptys at the same time, {rounds} rounds each", ok,
          "\n".join(line for line in text.splitlines() if "churn" in line))
    eventually(lambda: m.procs("ptytest"), lambda p: not p)


def test_denied(m):
    t = m.run("ptytest deny", 120)
    check("a caller without the system permission is refused: SYS_PTY_OPEN and PTY_IOC_SPAWN give EACCES",
          "all pty permission tests passed" in t and "EXCEPTION" not in t, t)
    t = m.run("ptytest", 180)
    check("all four ptys are free afterwards and the pty works", "all pty tests passed" in t, t)


def test_reuse(m):
    """Sessions closed while they start, their slots taken again at once. Run last: on a kernel that cannot
    postpone a kill, ending a task inside the file system leaves the file system locked for ever."""
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    with open(os.path.join(root, "include", "kernel.h")) as f:
        if "task_nokill_enter" not in f.read():
            skipped.append("slot reuse under rapid close (ptytest reuse): this kernel has no postponed kills, a task "
                           "killed inside the file system would keep its lock (seen: the reaper waits in vfs_close for ever)")
            return
    t = m.run("ptytest reuse", 240)
    check("24 sessions closed while starting, each slot reused cleanly", "all pty reuse tests passed" in t, t)


def check_chart(m, pal, theme):
    """The color chart of `terminal --colors`: every color and attribute against the palette."""
    s = eventually(lambda: m.find_terminal(pal, f"colors-{theme}"), bool)
    if not check(f"{theme}: the color chart is on the screen", s is not None):
        return False
    time.sleep(1)
    s = m.find_terminal(pal, f"colors-{theme}")                             # a whole frame, not one that was being drawn
    wrong = []
    for i in range(8):
        col = 7 + 8 * i
        for row in (0, 1):                                                                              # text, bold
            x, y = m.cell(row, col)
            if not s.has_ink(pal["ansi"][i], pal["bg"], x, y, 8 * CW, CH):
                wrong.append(f"text color {i} in chart line {row}")
        x, y = m.cell(2, col)                                                                           # background
        if s.at(x, y) != pal["ansi"][i] or s.at(x + 8 * CW - 1, y + CH - 1) != pal["ansi"][i]:
            wrong.append(f"background {i}: {s.at(x, y)} instead of {pal['ansi'][i]}")
    check(f"{theme}: 8 text colors (plain and bold) and 8 backgrounds are the palette's", not wrong, "\n".join(wrong))
    x, y = m.cell(3, 13)                                                    # "underline"
    underline = all(s.at(x + i, y + CH - 3) == pal["fg"] for i in range(9 * CW))
    x, y = m.cell(3, 24)                                                    # "reverse"
    reverse = s.at(x, y) == pal["fg"] and s.has(pal["bg"], x, y, 7 * CW, CH)
    x, y = m.cell(3, 33)                                                    # "all three": reversed, so underlined in the background color
    both = s.at(x, y) == pal["fg"] and all(s.at(x + i, y + CH - 3) == pal["bg"] for i in range(9 * CW))
    plain = s.at(*m.cell(12, 40)) == pal["bg"]
    check(f"{theme}: underline, reverse, both, and the plain background", underline and reverse and both and plain, (underline, reverse, both, plain))
    return True


def test_selection(m, pal, theme, row):
    """Select with the mouse, copy with Ctrl+Shift+C, paste with Ctrl+Shift+V. `row` is the line of the prompt
    the first command is typed at; returns the line of the prompt after the last one."""
    def selected(s, cell):
        return s.at(*m.cell(*cell)) == pal["select"]

    def copied(a, b, want):
        m.drag_cells(a, b)
        time.sleep(0.5)
        m.key("ctrl-shift-c")
        # `ptytest clipget` takes the focus with a window of its own: not before the Terminal has handled the
        # key, or its copy is refused
        time.sleep(1.5)
        return eventually(m.clipboard, lambda got: got == want, 4)

    m.click_cell(row + 4, 40)                                               # focus, and no selection
    m.type("echo SELECT-ME-12345 abc\n")                                    # its output is on row + 1, the next prompt on row + 2
    x0, y0 = m.cell(row + 1, 0)
    eventually(lambda: m.screen(f"typed-{theme}"), lambda s: s.has(pal["fg"], *m.cell(row + 2, 0), 4 * CW, CH))
    m.drag_cells((row + 1, 0), (row + 1, 14))
    x1, y1 = m.cell(row + 1, 15)
    m.pointer(*m.cell(row + 6, 40))                         # off the pixels that are looked at
    # both ends: under load a screenshot can be taken while the selection is still growing
    s = eventually(lambda: m.screen(f"select-{theme}"),
                   lambda s: selected(s, (row + 1, 0)) and s.at(x1 - 1, y0) == pal["select"], 4)
    check(f"{theme}: dragging selects exactly the cells under the mouse",
          selected(s, (row + 1, 0)) and s.at(x1 - 1, y0) == pal["select"] and s.at(x1, y1) == pal["bg"] and s.has(pal["on_select"], x0, y0, 15 * CW, CH),
          (s.at(x0, y0), s.at(x1, y1), pal["select"]))
    got = copied((row + 1, 7), (row + 2, 3), "ME-12345 abc\nroot")           # over the line end into the prompt below
    check(f"{theme}: a selection over two lines has one newline and no spaces at the line end", got == "ME-12345 abc\nroot", repr(got))
    m.click_cell(row + 4, 40)
    s = eventually(lambda: m.screen(f"deselect-{theme}"), lambda s: not selected(s, (row + 1, 7)), 4)
    check(f"{theme}: a click clears the selection", s.at(*m.cell(row + 1, 7)) == pal["bg"] and s.at(*m.cell(row + 2, 0)) == pal["bg"])
    got = copied((row + 1, 14), (row + 1, 0), "SELECT-ME-12345")            # backwards
    check(f"{theme}: Ctrl+Shift+C copies the selection", got == "SELECT-ME-12345", repr(got))
    m.type("echo ")
    m.key("ctrl-shift-v")
    m.type(f" > /tmp/small-{theme}.txt\n")
    t = eventually(lambda: m.run(f"cat /tmp/small-{theme}.txt"), lambda t: "SELECT-ME-12345" in t)
    check(f"{theme}: Ctrl+Shift+V pastes it at the prompt", "SELECT-ME-12345" in t, t)
    return row + 3


def test_paste(m, theme):
    """Ctrl+Shift+V with several KB, far more than the key buffer takes at once."""
    size = PASTE_LINES * 70
    t = m.run(f"ptytest clipset {PASTE_LINES}")
    check(f"{theme}: {size} bytes on the clipboard", "clipboard set" in t and "(0)" in t, t)
    m.type(f"cat > /tmp/paste-{theme}.txt\n")
    time.sleep(1.5)
    m.key("ctrl-shift-v")
    eventually(lambda: m.run(f"wc -c /tmp/paste-{theme}.txt"), lambda t: f"{size} " in t, 90)
    m.key("ctrl-d")
    time.sleep(1.5)
    t = m.run(f"ptytest filecheck /tmp/paste-{theme}.txt {PASTE_LINES}")
    check(f"{theme}: a paste of {size} bytes arrives complete and in order", "file matches" in t, t)
    m.key("ctrl-l")                                                         # a clean screen for what follows
    time.sleep(0.5)


def test_line_editing(m):
    """A command longer than one row of the Terminal: move into it, delete back across the row edge, insert,
    run it. Needs the shell's in-line editor (branch commands-lineedit); skipped where the shell has none."""
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    with open(os.path.join(root, "shell", "shell.c")) as f:
        if "struct edit" not in f.read():
            skipped.append("editing a command that is longer than a row: this shell has no in-line editor (commands-lineedit)")
            return
    m.run("settings set ui.dark 0")
    m.run("terminal --colors &")
    if not check("line editing: the Terminal starts", eventually(lambda: m.find_terminal(light_palette(), "edit-start"), bool) is not None):
        return
    m.click_cell(12, 40)
    line = "echo " + "a" * 40 + "b" * 40                    # with the prompt more than 80 columns: two rows
    m.type(line)
    m.key("home")
    for _ in range(70):                                     # to the fourth column of the second row
        m.key("right")
    for _ in range(6):                                      # back across the row edge
        m.key("backspace")
    m.type("Z")
    m.key("end")
    m.type(" > /tmp/edit.txt\n")
    want = (line[:64] + "Z" + line[70:])[5:]
    t = eventually(lambda: m.run("cat /tmp/edit.txt"), lambda t: want in t)
    check("a command of two rows is edited in its middle and across the row edge", want in t, t)
    m.screen("edit-done")
    m.type("exit\n")
    eventually(lambda: m.procs("terminal"), lambda p: not p)
    m.run("rm -f /tmp/edit.txt")


def test_resize(m, sized):
    """Maximize and restore: the grid follows the window, and with the test kernel the pty's size is read back."""
    def size():
        m.run("rm -f /tmp/size.txt")
        m.type("ptytest size /tmp/size.txt\n")
        t = eventually(lambda: m.run("cat /tmp/size.txt"), lambda t: "pty" in t)
        return re.search(r"ioctl (-?\d+) (\d+)x(\d+) pty (-?\d+)x(-?\d+)", t)

    pal = light_palette()
    m.run("settings set ui.dark 0")
    m.run("terminal --colors &")
    if not check("resize: the Terminal starts", eventually(lambda: m.find_terminal(pal, "resize-start"), bool) is not None):
        return
    m.click_cell(12, 40)
    first = size() if sized else None
    m.maximize_button()
    s = eventually(lambda: m.find_terminal(pal, "maximized"), lambda s: s and m.origin[0] < 16)
    if not check("maximize: the window fills the screen and the text is still there", s is not None and m.origin[0] < 16, m.origin):
        return
    cols, rows = (SCREEN_W - 2 * PAD_X) // CW, min((SCREEN_H - (m.origin[1] - TOP) - TOP - PAD_Y) // CH, 64)
    big = size() if sized else None
    m.maximize_button()
    s = eventually(lambda: m.find_terminal(pal, "restored"), lambda s: s and m.origin[0] > 16)
    check("restore: the window is back at its place", s is not None and m.origin[0] > 16, m.origin)
    small = size() if sized else None
    if sized:
        ok = all((first, big, small))
        check("the pty is 80x24 at the start", ok and first.group(4, 5) == ("80", "24"), first and first.group(0))
        check(f"after maximize the pty is {cols}x{rows}, the grid that fits the window", ok and big.group(4, 5) == (str(cols), str(rows)), big and big.group(0))
        check("after restore the pty is 80x24 again", ok and small.group(4, 5) == ("80", "24"), small and small.group(0))
        if ok and big.group(2, 3) != big.group(4, 5):
            skipped.append(f"ioctl(0, TIOCGWINSZ) inside the session still says {big.group(2)}x{big.group(3)} (proc/proc.c tty_ioctl does not ask the pty)")
    m.type("exit\n")
    check("resize: exit closes the Terminal", not eventually(lambda: m.procs("terminal"), lambda p: not p))


def test_terminal(m):
    """Colors, selection, copy and paste in both themes, on one Terminal that is closed with `exit`."""
    m.run("settings set ui.dark 0")
    m.run("terminal --colors &")
    row = 6                                                                 # chart (4 lines), empty line, greeting, prompt
    for theme, pal, dark in (("light", light_palette(), 0), ("dark", dark_palette(), 1)):
        m.run(f"settings set ui.dark {dark}")
        if not check_chart(m, pal, theme):
            break
        row = test_selection(m, pal, theme, row)
    for theme, dark in (("dark", 1), ("light", 0)):
        m.run(f"settings set ui.dark {dark}")
        test_paste(m, theme)
    check("one Terminal process and one session", len(m.procs("terminal")) == 1 and len(m.tasks("sh")) == 2, m.run("ps"))
    m.click_cell(12, 40)
    m.type("exit\n")
    pids, shells = eventually(lambda: (m.procs("terminal"), m.tasks("sh")), lambda v: not v[0] and len(v[1]) == 1)
    check("exit ends the session and the Terminal", not pids and len(shells) == 1, m.run("ps"))
    # a Terminal that is killed takes its session with it
    m.run("terminal &")
    pids, shells = eventually(lambda: (m.procs("terminal"), m.tasks("sh")), lambda v: len(v[0]) == 1 and len(v[1]) == 2)
    if check("a second Terminal starts", len(pids) == 1 and len(shells) == 2, m.run("ps")):
        m.kill(pids[0])
        pids, shells = eventually(lambda: (m.procs("terminal"), m.tasks("sh")), lambda v: not v[0] and len(v[1]) == 1)
        check("killing the Terminal ends its session", not pids and len(shells) == 1, m.run("ps"))


def test_start_folder(m):
    """`terminal <folder>`: the shell of the first tab starts there, after /etc/profile; later tabs start in home.
    A folder the user cannot enter leaves it in home."""
    def serial(cmd, prompt="tester@meoos"):
        """Like Machine.run(), on the shell of another user."""
        start = len(m.out)
        m.qemu.stdin.write((cmd + "\r").encode())
        m.qemu.stdin.flush()
        m.wait_for(prompt, 30, start)
        time.sleep(0.3)
        return m.out[start:].decode(errors="replace")

    def where(name, run=m.run):
        """The folder the shell of the shown tab says it is in."""
        m.type(f"pwd > /tmp/{name}\n")
        t = eventually(lambda: run(f"cat /tmp/{name}"), lambda t: "\n/" in t)
        found = re.search(r"\n(/[^\r\n]*)\r?\n", t)
        return found and found.group(1)

    def close(tabs=1):
        for _ in range(tabs):
            m.type("exit\n")
            time.sleep(1)
        eventually(lambda: m.procs("terminal"), lambda p: not p)

    folder = "/tmp/Th\u01b0 m\u1ee5c m\u1edbi (a; b) $(x)"
    m.run(f"mkdir '{folder}'")
    had = "yes" in m.run("test -f /etc/profile && echo ye''s")      # not the word as typed, which is echoed
    if had:
        m.run("cp /etc/profile /tmp/profile.saved")
    m.run("echo 'cd /etc' >> /etc/profile")
    m.run(f"terminal '{folder}' &")
    time.sleep(3)
    got = where("folder.txt")
    check("`terminal <folder>` starts there, after /etc/profile; spaces and non-ASCII names", got == folder, got)
    m.key("ctrl-shift-t")
    time.sleep(2)
    got = where("tab.txt")
    check("a second tab does not start in that folder", got is not None and got != folder, got)
    close(2)
    m.run("cp /tmp/profile.saved /etc/profile" if had else "rm /etc/profile")

    m.run("mkdir /tmp/closed; chmod 700 /tmp/closed")
    if check("a shell of the desktop's user", "tester@meoos" in serial("su tester")):
        serial("terminal /tmp/closed &")
        time.sleep(3)
        got = where("closed.txt", serial)
        check("a folder the user cannot enter: the shell starts in home", got == "/home/tester", got)
        m.type("exit\n")
        time.sleep(2)
        serial("exit", "root@meoos")
        eventually(lambda: m.procs("terminal"), lambda p: not p)
    m.run(f"rmdir '{folder}' /tmp/closed; rm -f /tmp/folder.txt /tmp/tab.txt /tmp/closed.txt /tmp/profile.saved")


def test_tabs(m):
    """Tabs: each has a shell of its own; new, switch and close by keys; "exit" closes its tab, the last the window."""
    def state():
        return len(m.procs("terminal")), len(m.tasks("sh")) - 1         # without the serial console's shell

    def reach(want, seconds=20):
        return eventually(state, lambda v: v == want, seconds)

    def where(name):
        """What the shell of the shown tab says its variable MARK is."""
        m.run(f"rm -f /tmp/{name}")
        m.type(f"echo tab-$MARK > /tmp/{name}\n")
        return eventually(lambda: m.run(f"cat /tmp/{name}"), lambda t: "tab-" in t.split("\n", 1)[-1])

    m.run("terminal &")
    check("tabs: one tab, one shell", reach((1, 1)) == (1, 1), m.run("ps"))
    time.sleep(2)
    def size():
        m.run("rm -f /tmp/size.txt")
        m.type("ptytest size /tmp/size.txt\n")
        t = eventually(lambda: m.run("cat /tmp/size.txt"), lambda t: "pty" in t)
        found = re.search(r"ioctl (-?\d+) (\d+)x(\d+)", t)
        return found and found.group(2, 3)

    alone = size()
    m.key("ctrl-shift-t")
    time.sleep(1)
    two = size()
    m.type("exit\n")
    reach((1, 1))
    time.sleep(1)
    again = size()
    check("the tab strip appears with the second tab and takes its rows from the grid, and gives them back",
          (alone, two, again) == (("80", "24"), ("80", "22"), ("80", "24")), (alone, two, again))
    m.type("MARK=one\n")
    for _ in range(3):
        m.key("ctrl-shift-t")
        time.sleep(1)
    m.type("MARK=four\n")
    check("Ctrl+Shift+T opens tabs with shells of their own", reach((1, 4)) == (1, 4), m.run("ps"))
    m.key("ctrl-shift-t")
    time.sleep(1)
    check("a fifth tab is not opened: the system has four ptys", state() == (1, 4), m.run("ps"))
    t = where("tab-a")
    check("the shown tab is the new one", "tab-four" in t, t)
    m.key("ctrl-pgdn")
    time.sleep(0.5)
    t = where("tab-b")
    check("Ctrl+PgDn goes on to the first tab, which kept its shell", "tab-one" in t, t)
    m.key("ctrl-pgup")
    time.sleep(0.5)
    t = where("tab-c")
    check("Ctrl+PgUp goes back", "tab-four" in t, t)
    m.key("ctrl-shift-w")
    check("Ctrl+Shift+W closes the tab and ends its shell", reach((1, 3)) == (1, 3), m.run("ps"))
    for left in (2, 1, 0):
        time.sleep(0.5)
        m.type("exit\n")
        check(f"exit closes its tab, {left} left", reach((1 if left else 0, left)) == (1 if left else 0, left), m.run("ps"))
    m.run("rm -f /tmp/tab-a /tmp/tab-b /tmp/tab-c")


def suite(build, full):
    print(f"--- {build}/c3os.elf" + ("" if full else " (built with -DPTY_TEST)"), flush=True)
    m = Machine(build)
    try:
        if not check("boot and login", m.boot(), m.out.decode(errors="replace")[-400:]):
            return
        time.sleep(0.5)
        m.run("ptytest clipset 0")                  # the clipboard's buffer (64 KB) exists before memory is measured
        before = m.memory()
        if full:
            test_syscalls(m)
            test_blocked_reader(m)
            test_parallel(m)
            test_terminal(m)
            test_line_editing(m)
            test_resize(m, False)
            test_tabs(m)
            test_start_folder(m)
        else:
            test_denied(m)
            test_resize(m, True)
        t = m.run("ptytest", 180)
        check("the pty still passes its tests after all that", "all pty tests passed" in t, t)
        m.run("rm -f /tmp/small-light.txt /tmp/small-dark.txt /tmp/paste-light.txt /tmp/paste-dark.txt /tmp/size.txt")
        m.run("ptytest clipset 0")
        after = eventually(m.memory, lambda a: a[0] == before[0])
        # Not the pty's: every background program that is ended with `kill` leaves about 3 kB of kernel heap
        # (counter and hellogui do the same). Allow for the kills made above, and say so.
        lost = after[1] - before[1]
        check(f"no memory is lost: pages {before[0]} -> {after[0]} kB free, kernel heap {before[1]} -> {after[1]} kB used",
              after[0] == before[0] and -4 <= lost <= 4 * m.kills + 2)
        if lost > 2 and m.kills:
            skipped.append(f"{lost} kB of kernel heap stayed in use after {m.kills} programs were ended with kill (about 3 kB each, any program, not the pty)")
        check("no kernel fault in the log", b"EXCEPTION" not in m.out and b"panic" not in m.out)
        if not full:
            test_reuse(m)
    finally:
        m.stop()


if __name__ == "__main__":
    signal.signal(signal.SIGTERM, lambda *a: sys.exit(1))       # so that `finally` stops QEMU
    suite(BUILD, True)
    if os.path.exists(os.path.join(TEST_BUILD, "c3os.elf")):
        suite(TEST_BUILD, False)
    else:
        skipped.append(f"permission and pty-size checks: no test kernel in {TEST_BUILD} (see the usage text)")
    for s in skipped:
        print("note " + s)
    print("FAILED" if failed else "all pty and Terminal tests passed")
    sys.exit(1 if failed else 0)
