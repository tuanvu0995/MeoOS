#!/usr/bin/env python3
"""Measure the MeoOS display server in QEMU (see docs/graphics/compositor-perf.md).

    tools/guiperf.py measure [--runs 3] [--icount 1] [--out DIR]   run the scenarios, print a table
    tools/guiperf.py idle    [--runs 3] [--icount 0]                four apps open and untouched for 30 s
    tools/guiperf.py input   [--runs 3] [--icount 0]                pointer movement and wheel scrolling over apps
    tools/guiperf.py keys    [--runs 3] [--icount 0]                key to screen only: single keys into Editor
    tools/guiperf.py soak    [--cycles 200] [--out DIR]             open/drag/minimize/maximize/close many times, check for leaks
    tools/guiperf.py shots   [--out DIR]                            reference screenshots of fixed scenes
    tools/guiperf.py profile                                        which functions use the CPU (sampled)

Each run boots its own QEMU (no window, no TCP ports: the serial console is a pipe and the monitor a unix
socket in a temporary directory) on a private copy of a disk image, drives it with QMP input events and
reads the guest's own counters with the "guiperf" shell command.

--icount N makes guest time a function of the executed instructions (one instruction = 2^N ns), so CPU
times are instruction counts and do not depend on how busy the host is.
"""
import argparse, json, os, re, shutil, socket, subprocess, sys, tempfile, threading, time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
GUI_W, GUI_H = 800, 600                 # replaced by the size the display server reports when it starts
SCREEN = "ramfb"                        # --screen: the display device
# The machine, for tools that import this one and need another (tools/gpu-measure.py)
QEMU, CPU, MEMORY, DISPLAY = "qemu-system-aarch64", ["-cpu", "cortex-a57"], "128M", "none"
MACHINE = "virt,gic-version=2,highmem-ecam=off"     # HVF has no GICv2: "virt,gic-version=3,..." with it
PROMPT = re.compile(r"[\w-]+@meoos:[^\n#$]*[#$] ")


class Win:
    def __init__(self, **kv):
        self.__dict__.update(kv)

    def button(self, i):            # 0 close, 1 minimize, 2 maximize
        return self.btn_x + i * self.btn_step, self.btn_y

    def grip(self):                 # a point of the title bar that moves the window
        return self.x + self.w * 2 // 3, self.btn_y

    def __repr__(self):
        return f"Win({self.title!r} {self.x},{self.y} {self.w}x{self.h})"


class VM:
    def __init__(self, elf, disk, out, icount=None, tag="vm"):
        self.out = out
        self.sock_dir = tempfile.mkdtemp(prefix="guiperf")      # not in `out`: that may be a volume without sockets
        self.sock_path = os.path.join(self.sock_dir, "qmp")
        self.sock_path2 = os.path.join(self.sock_dir, "qmp2")           # a second monitor for the profiler
        args = [QEMU, "-M", MACHINE, *CPU, "-smp", os.environ.get("QEMU_SMP", "2"), "-m", MEMORY,
                "-kernel", elf, "-device", SCREEN, "-device", "virtio-keyboard-device",
                "-device", "virtio-tablet-device", "-global", "virtio-mmio.force-legacy=false",
                "-device", "virtio-rng-device",      # the guest's entropy, which account passwords need
                "-drive", f"file={disk},if=none,format=raw,id=hd0", "-device", "virtio-blk-device,drive=hd0",
                "-display", DISPLAY, "-serial", "stdio", "-monitor", "none",
                "-qmp", f"unix:{self.sock_path},server=on,wait=off",
                "-qmp", f"unix:{self.sock_path2},server=on,wait=off"]
        if icount is not None:
            args += ["-icount", f"shift={icount},align=off,sleep=on"]
        self.log = open(os.path.join(out, f"{tag}-serial.log"), "wb")
        self.p = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.buf = ""
        self.all = ""
        self.lock = threading.Lock()
        threading.Thread(target=self._reader, daemon=True).start()
        self.q = socket.socket(socket.AF_UNIX)
        for attempt in range(100):                  # the socket file appears a moment before QEMU listens on it
            try:
                self.q.connect(self.sock_path)
                break
            except (FileNotFoundError, ConnectionRefusedError):
                if attempt == 99 or self.p.poll() is not None:
                    raise
                time.sleep(0.05)
        self.qf = self.q.makefile("rw")
        self.qf.readline()
        self.qmp("qmp_capabilities")

    def _reader(self):
        while True:
            b = self.p.stdout.read1(4096)
            if not b:
                return
            self.log.write(b)
            self.log.flush()
            with self.lock:
                t = b.decode("utf-8", "replace")
                self.buf += t
                self.all += t

    def qmp(self, cmd, **args):
        self.qf.write(json.dumps({"execute": cmd, "arguments": args}) + "\n")
        self.qf.flush()
        while True:
            r = json.loads(self.qf.readline())
            if "return" in r:
                return r["return"]
            if "error" in r:
                raise RuntimeError(f"{cmd}: {r['error']}")

    def wait_for(self, pattern, timeout=60):
        rx = re.compile(pattern) if isinstance(pattern, str) else pattern
        end = time.time() + timeout
        while time.time() < end:
            with self.lock:
                m = rx.search(self.buf)
                if m:
                    text = self.buf[:m.end()]
                    self.buf = self.buf[m.end():]
                    return text
            if self.p.poll() is not None:
                raise RuntimeError("QEMU exited")
            time.sleep(0.02)
        with self.lock:
            tail = self.buf[-400:]
        raise TimeoutError(f"no {rx.pattern!r} in serial output; tail: {tail!r}")

    def send(self, text):
        self.p.stdin.write(text.encode())
        self.p.stdin.flush()

    def sh(self, line, timeout=60):
        """Run a shell command on the serial console and return its output."""
        with self.lock:
            self.buf = ""
        self.send(line + "\r")
        text = self.wait_for(PROMPT, timeout)
        return text.replace("\r", "")

    def login(self):
        self.wait_for(r"login: ", 120)
        self.send("root\r")
        self.wait_for(PROMPT, 30)
        end = time.time() + 60
        while "[gui] " not in self.all and time.time() < end:       # the display server starts a moment later
            time.sleep(0.1)
        m = re.search(r"\[gui\] (\d+)x(\d+) display", self.all)
        if m:
            global GUI_W, GUI_H
            GUI_W, GUI_H = int(m.group(1)), int(m.group(2))
        self.sign_in()
        time.sleep(1.5)

    def status(self, line):
        """The exit status of a shell command."""
        return int(re.search(r"@@(\d+)@@", self.sh(line + "; echo @@$?@@")).group(1))

    def sign_in(self):
        """Past the first-boot and login screens (docs/ui/login-lock.md), without a password, as only the console's
        root may; as tests/c3test/vm.py does it. Where the desktop may not run as root, an ordinary account
        `tester` is made for it. The serial shell stays root."""
        if self.status("session login root -n") == 0:
            return
        self.status("id tester >/dev/null 2>&1 || useradd tester")
        if self.status("session login tester -n") != 0:
            raise RuntimeError("could not sign in to the desktop: " + self.sh("session"))

    # ---- input ----
    def move(self, x, y):
        ev = [{"type": "abs", "data": {"axis": "x", "value": (x * 32768 + 16384) // GUI_W}},
              {"type": "abs", "data": {"axis": "y", "value": (y * 32768 + 16384) // GUI_H}}]
        self.qmp("input-send-event", events=ev)

    def button(self, down, name="left"):
        self.qmp("input-send-event", events=[{"type": "btn", "data": {"down": down, "button": name}}])

    def click(self, x, y, hold=0.06):
        self.move(x, y)
        time.sleep(0.05)
        self.button(True)
        time.sleep(hold)
        self.button(False)
        time.sleep(0.05)

    def drag(self, x0, y0, x1, y1, steps=30, dt=0.016):
        self.move(x0, y0)
        time.sleep(0.05)
        self.button(True)
        time.sleep(0.05)
        for i in range(1, steps + 1):
            self.move(x0 + (x1 - x0) * i // steps, y0 + (y1 - y0) * i // steps)
            time.sleep(dt)
        self.button(False)
        time.sleep(0.05)

    def key(self, qcode, shift=False, hold=0.012):
        def ev(code, down):
            return {"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": code}}}
        if shift:
            self.qmp("input-send-event", events=[ev("shift", True)])
        self.qmp("input-send-event", events=[ev(qcode, True)])
        time.sleep(hold)
        self.qmp("input-send-event", events=[ev(qcode, False)])
        if shift:
            self.qmp("input-send-event", events=[ev("shift", False)])

    def type(self, text, dt=0.05):
        names = {" ": "spc", "\n": "ret", ".": "dot", ",": "comma", "-": "minus"}
        for c in text:
            self.key(names.get(c, c.lower()), shift=c.isupper())
            time.sleep(dt)

    def shot(self, name):
        path = os.path.join(self.out, name)
        self.qmp("screendump", filename=path, format="png")
        return path

    # ---- guest counters ----
    def windows(self):
        """{title: Win} as the display server sees them, back to front (outer x, y; client w, h)."""
        res = {}
        for line in self.sh("guiperf wins").splitlines():
            if line.startswith("[guiperf] win "):
                head, title = line.split(" title=", 1)
                kv = {k: int(v) for k, v in (p.split("=") for p in head.split()[2:])}
                res[title.strip()] = Win(title=title.strip(), **kv)
        return res

    def reset(self):
        self.sh("guiperf reset")

    def stats(self):
        text = self.sh("guiperf")
        st = {"tasks": {}}
        for line in text.splitlines():
            if not line.startswith("[guiperf] "):
                continue
            kv = dict(p.split("=", 1) for p in line.split()[1:] if "=" in p)
            if "wall_us" in kv:
                st.update({k: int(v) for k, v in kv.items()})
            elif line.startswith("[guiperf] task"):
                st["tasks"][kv["name"]] = st["tasks"].get(kv["name"], 0) + int(kv["cpu_us"])
            elif line.startswith("[guiperf] parts"):
                st["parts"] = {k: int(v) for k, v in kv.items()}
            elif line.startswith("[guiperf] keys"):
                st["keys"] = {k: int(v) for k, v in kv.items()}
            elif line.startswith("[guiperf] mem"):
                st["mem"] = {k: int(v) for k, v in kv.items()}
        return st

    def frames(self):
        text = self.sh("guiperf frames", 120)
        return [(float(m.group(1)), int(m.group(2)), int(m.group(3)))
                for m in re.finditer(r"t_ms=([\d.]+) dur_us=(\d+) damage_px=(\d+)", text)]

    def quit(self):
        try:
            self.qmp("quit")
        except Exception:
            pass
        try:
            self.p.wait(5)
        except Exception:
            self.p.kill()
        self.log.close()
        shutil.rmtree(self.sock_dir, ignore_errors=True)


def boot(args, tag):
    """A VM on a private copy of the template disk (created by a first boot, which formats it)."""
    os.makedirs(args.out, exist_ok=True)
    template = os.path.join(args.out, "disk-template.img")
    if not os.path.exists(template):
        with open(template, "wb") as f:
            f.truncate(64 << 20)
        vm = VM(args.elf, template, args.out, None, "format")
        vm.login()
        vm.sh("echo The quick brown fox jumps over the lazy dog. > /notes.txt")
        vm.sh("sync")
        time.sleep(1)
        vm.quit()
    disk = os.path.join(args.out, f"disk-{tag}-{os.getpid()}.img")
    shutil.copyfile(template, disk)
    vm = VM(args.elf, disk, args.out, args.icount, tag)
    vm.disk = disk
    try:
        vm.login()
    except BaseException:
        shutdown(vm)
        raise
    return vm


def shutdown(vm):
    vm.quit()
    os.unlink(vm.disk)


def gui_wait(vm, n, timeout=30):
    """Wait until n windows exist."""
    end = time.time() + timeout
    while time.time() < end:
        w = vm.windows()
        if len(w) >= n:
            return w
        time.sleep(0.3)
    raise TimeoutError(f"expected {n} windows, have {vm.windows()}")


APPS3 = ["hellogui", "explorer", "editor /notes.txt"]
APPS5 = APPS3 + ["taskmgr", "counter"]


def open_apps(vm, apps):
    for i, a in enumerate(apps):
        vm.sh(a + " &")
        gui_wait(vm, i + 1)
    time.sleep(1.5)
    return vm.windows()


def find(wins, prefix):
    for t, v in wins.items():
        if t.lower().startswith(prefix.lower()) and not v.min:
            return v
    raise KeyError(f"no window titled {prefix}* in {list(wins)}")


def measure_for(vm, seconds, action=None):
    """Reset the counters, run action (or wait) and return the counters after `seconds` of guest time."""
    vm.reset()
    t0 = time.time()
    if action:
        action()
    # wait in guest time: under --icount a busy guest can be slower than the host clock
    while True:
        st = vm.stats()
        if st["wall_us"] >= seconds * 1e6 or time.time() - t0 > seconds * 20:
            return st
        time.sleep(min(1.0, max(0.05, seconds - st["wall_us"] / 1e6)))


def scenario_idle(vm):
    time.sleep(2)
    return measure_for(vm, 10)


def scenario_static(vm, apps):
    open_apps(vm, apps)
    return measure_for(vm, 10)


def scenario_drag(vm):
    """Drag the front window (of 5) around a rectangle: 4 x 60 pointer positions, one every 16 ms."""
    wins = vm.windows()
    gx, gy = list(wins.values())[-1].grip()     # the last one listed is in front

    def act():
        px, py = gx, gy
        vm.move(px, py); time.sleep(0.05)
        vm.button(True); time.sleep(0.05)
        for dx, dy in ((-200, 0), (0, 120), (200, 0), (0, -120)):
            for i in range(1, 61):
                vm.move(px + dx * i // 60, py + dy * i // 60)
                time.sleep(0.016)
            px += dx; py += dy
        vm.button(False)
    return measure_for(vm, 6, act)


def scenario_focus(vm, cycles=8):
    """Click Files and Task Manager in turn, `cycles` times, each where the other does not cover it: each click
    raises one and gives it the focus."""
    wins = vm.windows()
    a, b = find(wins, "Files"), find(wins, "Task Manager")

    def outside(w, o):          # a point of w's client area that is not in o's
        for y in range(w.y + w.h - 8, w.y, -16):
            for x in range(w.x + 8, w.x + w.w, 16):
                if not (o.x <= x < o.x + o.w and o.y - 40 <= y < o.y + o.h):
                    return x, y
        raise ValueError(f"{w} is covered by {o}")
    points = [outside(a, b), outside(b, a)]

    def act():
        for i in range(cycles):
            vm.click(*points[i % 2])
            time.sleep(0.4)
    return measure_for(vm, 2, act)


def scenario_openclose(vm, cycles=8):
    """Open the Hello example and close it with its close button, `cycles` times."""
    base = len(vm.windows())

    def act():
        for _ in range(cycles):
            vm.send("hellogui &\r")
            time.sleep(0.9)
            vm.click(*find(vm.windows(), "Hello").button(0))
            time.sleep(0.9)
    st = measure_for(vm, 2, act)
    st["windows_after"] = len(vm.windows()) - base
    return st


def scenario_typing(vm, chars=120):
    """Type into Editor, 20 characters per second."""
    wins = vm.windows()
    w = find(wins, "notes")
    vm.click(*w.grip())                         # raise it by its title bar, then click into the text
    time.sleep(0.5)
    vm.click(w.x + w.w // 2, w.y + w.top + w.h // 2)
    time.sleep(0.3)
    text = ("the quick brown fox jumps over the lazy dog " * 4)[:chars]
    return measure_for(vm, 8, lambda: vm.type(text, 0.038))


def scenario_key_latency(vm, keys=40):
    """Key to screen: single keys into Editor, far enough apart that every frame a key causes is over
    before the next key. The guest reports the time from reading the key to the end of the last frame
    that shows what the app drew for it."""
    def act():
        for c in ("abcdefghij" * 10)[:keys]:
            vm.key(c)
            time.sleep(0.35)
        time.sleep(0.4)
    return measure_for(vm, 1, act)


def scenario_maximize(vm, cycles=4):
    """Maximize and restore the front window."""
    title = list(vm.windows())[-1]

    def act():
        for _ in range(cycles * 2):
            vm.click(*vm.windows()[title].button(2))
            time.sleep(0.7)
    return measure_for(vm, 2, act)


def scenario_minimize(vm, cycles=4):
    """Minimize the front window with its title bar button and bring it back with its button in the top bar."""
    title = list(vm.windows())[-1]

    def act():
        for _ in range(cycles):
            vm.click(*vm.windows()[title].button(1))
            time.sleep(0.7)
            w = vm.windows()[title]
            vm.click(w.chip_x, w.chip_y)
            time.sleep(0.7)
    return measure_for(vm, 2, act)


def summarize(st):
    wall = st["wall_us"]
    gui = st["tasks"].get("gui", 0)
    idle = st["tasks"].get("idle", 0)
    return {
        "wall_s": wall / 1e6,
        "gui_cpu_pct": 100.0 * gui / wall,
        "all_cpu_pct": 100.0 * (wall - idle) / wall,
        "gui_cpu_ms": gui / 1e3,
        "frames": st["frames"],
        "fps": st["frames"] * 1e6 / wall,
        "wakeups_per_s": st["wakeups"] * 1e6 / wall,
        "ft_min_us": st["ft_min_us"], "ft_avg_us": st["ft_avg_us"], "ft_p95_us": st["ft_p95_us"], "ft_max_us": st["ft_max_us"],
        "damage_px": st["damage_px"], "drawn_px": st["drawn_px"], "fb_px": st["fb_px"],
        "mem": st.get("mem", {}),
        "parts": st.get("parts", {}),
        # everything that is neither the display server nor the idle loop: apps, shell, services
        "others_cpu_pct": 100.0 * sum(v for k, v in st["tasks"].items() if k not in ("gui", "idle")) / wall,
        "busiest_other": max(((v, k) for k, v in st["tasks"].items() if k not in ("gui", "idle")), default=(0, "-"))[1],
        "heap_mb": st.get("mem", {}).get("heap_used", 0) / 1048576,
        "keys": st.get("keys", {}),
    }


def cmd_measure(args):
    results = {}
    for run in range(args.runs):
        vm = boot(args, f"measure{run}")
        try:
            steps = [("idle desktop", lambda: scenario_idle(vm)),
                     ("3 windows, static", lambda: scenario_static(vm, APPS3)),
                     ("5 windows, static", lambda: (vm.sh("taskmgr &"), gui_wait(vm, 4), vm.sh("counter &"), gui_wait(vm, 5), time.sleep(1.5), measure_for(vm, 10))[-1]),
                     ("drag a window (5 open)", lambda: scenario_drag(vm)),
                     ("focus between two windows x8 (5 open)", lambda: scenario_focus(vm)),
                     ("open/close a window x8 (5 open)", lambda: scenario_openclose(vm)),
                     ("maximize/restore x4 (5 open)", lambda: scenario_maximize(vm)),
                     ("minimize/restore x4 (5 open)", lambda: scenario_minimize(vm)),
                     ("typing in Editor (5 open)", lambda: scenario_typing(vm)),
                     ("single keys in Editor (5 open)", lambda: scenario_key_latency(vm))]
            for name, fn in steps:
                s = summarize(fn())
                results.setdefault(name, []).append(s)
                print(f"run {run} {name}: gui {s['gui_cpu_pct']:.2f}% all {s['all_cpu_pct']:.2f}% frames {s['frames']} "
                      f"ft avg/p95/max {s['ft_avg_us']}/{s['ft_p95_us']}/{s['ft_max_us']} us, damage {s['damage_px']} px, parts {s['parts']}", flush=True)
                if "static" in name and s["others_cpu_pct"] > 2.0:      # nothing is happening: no app may keep the CPU busy
                    print(f"WARNING: {name}: tasks other than the display server use {s['others_cpu_pct']:.2f}% "
                          f"of the CPU (busiest: {s['busiest_other']}) - an idle app is spinning", flush=True)
            vm.shot(f"measure{run}-end.png")
        finally:
            shutdown(vm)
    with open(os.path.join(args.out, args.label + ".json"), "w") as f:
        json.dump(results, f, indent=1)
    print()
    print(table(results))


def spread(vals, fmt="{:.2f}"):
    lo, hi = min(vals), max(vals)
    mid = sorted(vals)[len(vals) // 2]
    return fmt.format(mid) if lo == hi else f"{fmt.format(mid)} ({fmt.format(lo)}-{fmt.format(hi)})"


def table(results):
    rows = ["| Scenario | GUI CPU % | GUI CPU ms | System CPU % | Other tasks CPU % (busiest) | Frames/s | Frame avg / p95 / max (us) | Damage px/frame | Drawn px/frame | Wakeups/s | Heap MB | Key to first / last frame ms, median |",
            "|---|---|---|---|---|---|---|---|---|---|---|---|"]
    for name, runs in results.items():
        g = lambda k: [r[k] for r in runs]
        rows.append(f"| {name} | {spread(g('gui_cpu_pct'))} | {spread(g('gui_cpu_ms'), '{:.0f}')} | {spread(g('all_cpu_pct'))} | "
                    f"{spread(g('others_cpu_pct'))} ({runs[0]['busiest_other']}) | {spread(g('fps'), '{:.1f}')} | "
                    f"{spread(g('ft_avg_us'), '{:.0f}')} / {spread(g('ft_p95_us'), '{:.0f}')} / {spread(g('ft_max_us'), '{:.0f}')} | "
                    f"{spread(g('damage_px'), '{:.0f}')} | {spread(g('drawn_px'), '{:.0f}')} | {spread(g('wakeups_per_s'), '{:.0f}')} | {spread(g('heap_mb'))} | "
                    + (f"{spread([r['keys']['first_med_us'] / 1000 for r in runs], '{:.1f}')} / {spread([r['keys']['last_med_us'] / 1000 for r in runs], '{:.1f}')} |"
                       if name.startswith("single keys") and runs[0].get("keys", {}).get("n") else "- |"))
    return "\n".join(rows)


def cmd_shots(args):
    """Fixed scenes for before/after comparison (compare with `cmp` or an image diff). The waits are long
    enough for a build that recomposes the whole screen on a busy host."""
    vm = boot(args, "shots")
    try:
        vm.move(GUI_W - 100, GUI_H - 100)
        vm.sh("date -s 2030-01-01 10:00:00")
        open_apps(vm, APPS3)
        time.sleep(3.6)
        vm.shot(f"{args.label}-3win.png")
        wins = vm.windows()
        gx, gy = find(wins, "Hello").grip()
        vm.click(gx, gy)                                # raise the first window
        time.sleep(2.4)
        vm.move(GUI_W - 100, GUI_H - 100); time.sleep(1.5)
        vm.shot(f"{args.label}-raised.png")
        vm.drag(gx, gy, gx + 200, gy + 150, steps=20)
        vm.move(GUI_W - 100, GUI_H - 100); time.sleep(2.4)
        vm.shot(f"{args.label}-dragged.png")
        vm.click(12, 12)                                # Start menu
        time.sleep(1.5)
        vm.move(60, 80); time.sleep(1.5)
        vm.shot(f"{args.label}-startmenu.png")
        vm.key("esc"); time.sleep(1.5)
        vm.sh("settings set ui.dark 1")
        time.sleep(4.5)
        vm.shot(f"{args.label}-dark.png")
        vm.sh("settings set ui.dark 0")
        time.sleep(3.0)
        w = find(vm.windows(), "notes")
        vm.click(*w.grip()); time.sleep(1.5)
        vm.click(*w.button(2)); time.sleep(3.6)         # maximize Editor
        vm.move(GUI_W - 100, GUI_H - 100); time.sleep(1.8)
        vm.shot(f"{args.label}-maximized.png")
        vm.click(*find(vm.windows(), "notes").button(1)); time.sleep(3.0)       # and minimize it
        vm.move(GUI_W - 100, GUI_H - 100); time.sleep(1.8)
        vm.shot(f"{args.label}-minimized.png")
        # System Settings, Users & Groups: a text field there reaches past the window's right edge, which is
        # what shows a drawing primitive that does not stop at the edge of its surface
        vm.sh("prefs &")
        end = time.time() + 30
        while time.time() < end and len(vm.windows()) < 4:
            time.sleep(0.3)
        time.sleep(3.0)
        vm.key("tab"); time.sleep(0.6)
        for _ in range(6):
            vm.key("down"); time.sleep(0.6)
        vm.move(GUI_W - 100, GUI_H - 100); time.sleep(3.0)
        vm.shot(f"{args.label}-users.png")
    finally:
        shutdown(vm)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("mode", choices=["measure", "idle", "input", "keys", "soak", "shots", "profile"])
    ap.add_argument("--elf", default=os.path.join(ROOT, "build-arm64", "c3os.elf"))
    ap.add_argument("--out", default=os.path.join(ROOT, "build-arm64", "guiperf"))
    ap.add_argument("--runs", type=int, default=3)
    ap.add_argument("--cycles", type=int, default=200)
    ap.add_argument("--icount", type=int, default=None, help="guest time = instructions * 2^N ns (deterministic)")
    ap.add_argument("--label", default="result")
    ap.add_argument("--screen", default="ramfb", choices=["ramfb", "virtio-gpu-pci"],
                    help="display device; a virtio-gpu screendump does not contain the hardware pointer")
    ap.add_argument("--nm", default="aarch64-elf-nm")
    ap.add_argument("--callers", action="store_true", help="profile: split by calling function")
    ap.add_argument("--task", default="gui", help="profile only this task ('' = all)")
    ap.add_argument("--what", default="typing", choices=["typing", "drag"], help="what to do while profiling")
    args = ap.parse_args()
    global SCREEN
    SCREEN = args.screen
    {"measure": cmd_measure, "idle": cmd_idle, "input": cmd_input, "keys": cmd_keys, "shots": cmd_shots, "soak": cmd_soak, "profile": cmd_profile}[args.mode](args)


def cmd_profile(args):
    """Where the CPU is: sample the guest's program counter through the QEMU monitor while Editor is typed
    into with five windows open, and count the samples per function (idle samples are left out)."""
    syms = []
    for line in subprocess.run([args.nm, "-n", args.elf], capture_output=True, text=True).stdout.splitlines():
        p = line.split()
        if len(p) == 3 and p[1] in "tT":
            syms.append((int(p[0], 16), p[2]))
        # The running task of core 0: cpus[0].current (include/smp.h: irq_stack_top, id, online, started, then
        # current at offset 24). The monitor's "info registers" shows core 0, so the samples are core 0's.
        if len(p) == 3 and p[2] == "cpus":
            cur_addr = int(p[0], 16) + 24
    import bisect
    addrs = [a for a, _ in syms]
    vm = boot(args, "profile")
    try:
        open_apps(vm, APPS5)
        wins = vm.windows()
        w = find(wins, "notes")
        vm.click(*w.grip()); time.sleep(0.5)
        vm.click(w.x + w.w // 2, w.y + w.top + w.h // 2); time.sleep(0.3)
        stop = threading.Event()
        counts, total = {}, [0]
        want_pid = -1
        for line in vm.sh("cat /proc/tasks").splitlines():
            p = line.split()
            if len(p) >= 7 and p[6] == args.task:
                want_pid = int(p[0])

        def sampler():
            q = socket.socket(socket.AF_UNIX)
            q.connect(vm.sock_path2)
            f = q.makefile("rw")
            f.readline()
            f.write('{"execute": "qmp_capabilities"}\n'); f.flush(); f.readline()
            while not stop.is_set():
                def hmp(c):
                    f.write(json.dumps({"execute": "human-monitor-command", "arguments": {"command-line": c}}) + "\n"); f.flush()
                    while True:             # skip events (STOP, RESUME)
                        line = f.readline()
                        if not line.strip():
                            if stop.is_set() or not line:
                                return ""
                            continue
                        r = json.loads(line)
                        if "return" in r or "error" in r:
                            return r.get("return", "")
                regs = hmp("info registers")
                m = re.search(r"PC=([0-9a-f]+)", regs)
                lr = re.search(r"X30=([0-9a-f]+)", regs)
                try:
                    task = int(hmp(f"xp /1gx {cur_addr:#x}").split(":")[1], 16)
                    pid = int(hmp(f"xp /1wx {task + 16:#x}").split(":")[1], 16)      # struct task: sp, cpu, id
                except (IndexError, ValueError):
                    pid, m = -2, None
                if args.task and pid != want_pid:
                    m = None
                    if pid:
                        total[0] += 1
                if m:
                    i = bisect.bisect_right(addrs, int(m.group(1), 16)) - 1
                    name = syms[i][1] if i >= 0 else "?"
                    if args.callers and lr:         # the return address: who called (exact in leaf functions)
                        k = bisect.bisect_right(addrs, int(lr.group(1), 16)) - 1
                        if k >= 0 and syms[k][1] != name:
                            name += " <- " + syms[k][1]
                    counts[name] = counts.get(name, 0) + 1
                    total[0] += 1
                time.sleep(0.002)
        t = threading.Thread(target=sampler)
        t.start()
        if args.what == "drag":
            for _ in range(3):
                scenario_drag(vm)
        else:
            vm.type("the quick brown fox jumps over the lazy dog " * 6, 0.038)
        stop.set()
        t.join()
        busy = total[0] - counts.get("arch_idle", 0)
        print(f"{total[0]} samples, {busy} outside the idle loop")
        for name, n in sorted(counts.items(), key=lambda kv: -kv[1])[:25]:
            if name != "arch_idle":
                print(f"{100.0 * n / max(busy, 1):6.1f}%  {name}")
    finally:
        shutdown(vm)


def key_line(st, keys):
    k = st["keys"]
    app = st["tasks"].get("editor", 0)
    return (f"keys {k['n']}: first frame median/p95/max {k['first_med_us'] / 1000:.1f}/{k['first_p95_us'] / 1000:.1f}/{k['first_max_us'] / 1000:.1f} ms, "
            f"last frame {k['last_med_us'] / 1000:.1f}/{k['last_p95_us'] / 1000:.1f}/{k['last_max_us'] / 1000:.1f} ms, "
            f"{k['frames'] / max(k['n'], 1):.2f} frames per key, editor {app / 1000 / keys:.2f} ms CPU per key, gui {st['tasks'].get('gui', 0) / 1000 / keys:.2f} ms per key")


def cmd_keys(args):
    """Only the key-to-screen scenario (single keys into Editor with five windows open), --runs times. The
    first run also checks the untouched desktop and prints the frame log of ten single keys."""
    for run in range(args.runs):
        vm = boot(args, f"keys{run}")
        try:
            vm.move(GUI_W - 100, GUI_H - 40)
            if run == 0:
                s = summarize(scenario_idle(vm))
                print(f"idle desktop: {s['fps']:.1f} frames/s, {s['damage_px']} px per frame, gui {s['gui_cpu_pct']:.2f}% of the CPU", flush=True)
            open_apps(vm, APPS5)
            w = find(vm.windows(), "notes")
            vm.click(*w.grip()); time.sleep(0.5)
            vm.click(w.x + w.w // 2, w.y + w.top + w.h // 2); time.sleep(1.0)
            print(f"run {run}: " + key_line(scenario_key_latency(vm, 40), 40), flush=True)
            if run == 0:
                time.sleep(1.0)
                vm.reset()
                for c in "klmnopqrst":
                    vm.key(c)
                    time.sleep(0.35)
                time.sleep(0.4)
                st = vm.stats()
                print("ten keys: " + key_line(st, 10))
                print("frames (ms since reset, duration us, damaged px): " + " ".join(f"{t:.0f}/{d}/{px}" for t, d, px in vm.frames()), flush=True)
        finally:
            shutdown(vm)


def cmd_idle(args):
    """Terminal, Editor, Files and System Settings open and nobody touching anything, for 30 s (guest
    time): what the display server and the apps cost when nothing happens."""
    rows = []
    for run in range(args.runs):
        vm = boot(args, f"idle{run}")
        try:
            vm.move(GUI_W - 100, GUI_H - 40)
            open_apps(vm, ["terminal", "editor /notes.txt", "explorer", "prefs"])
            time.sleep(2)
            s = summarize(measure_for(vm, 30))
            rows.append(s)
            print(f"run {run}: gui {s['gui_cpu_pct']:.2f}%, other tasks {s['others_cpu_pct']:.2f}% (busiest {s['busiest_other']}), "
                  f"idle {100 - s['all_cpu_pct']:.2f}%, {s['fps']:.1f} frames/s, frame avg {s['ft_avg_us']} us, "
                  f"damage {s['damage_px']} px/frame, heap {s['heap_mb']:.2f} MB", flush=True)
        finally:
            shutdown(vm)
    g = lambda k: [r[k] for r in rows]
    print(f"4 apps idle: GUI CPU {spread(g('gui_cpu_pct'))} %, other tasks {spread(g('others_cpu_pct'))} %, "
          f"machine idle {spread([100 - r['all_cpu_pct'] for r in rows])} %, frames/s {spread(g('fps'), '{:.1f}')}")
    with open(os.path.join(args.out, args.label + "-idle.json"), "w") as f:
        json.dump(rows, f, indent=1)


def wheel(vm, name, notches, dt=0.08):
    """`notches` wheel steps, name "wheel-up" or "wheel-down"."""
    for _ in range(notches):
        vm.button(True, name)
        vm.button(False, name)
        time.sleep(dt)


def scenario_pointer(vm, title, passes=3):
    """Move the pointer to and fro over a window without pressing: only hover marks may change."""
    w = find(vm.windows(), title)

    def act():
        for p in range(passes):
            y = w.y + w.top + w.h * (p + 1) // (passes + 1)
            for i in range(1, 121):
                vm.move(w.x + 4 + (w.w - 8) * i // 120, y)
                time.sleep(0.016)
    return measure_for(vm, 6, act)


def scenario_scroll(vm, title):
    """Scroll a window's content down and up again with the wheel."""
    w = find(vm.windows(), title)
    vm.move(w.x + w.w // 2, w.y + w.top + w.h // 2)
    time.sleep(0.5)

    def act():
        wheel(vm, "wheel-down", 30)
        wheel(vm, "wheel-up", 30)
    return measure_for(vm, 6, act)


def cmd_input(args):
    """What the display server and the apps cost while the pointer moves and while content scrolls."""
    results = {}
    for run in range(args.runs):
        vm = boot(args, f"input{run}")
        try:
            vm.sh("help > /long.txt")
            steps = []
            for app, title, scroll in (("prefs", "System Settings", False), ("explorer /bin", "Files", True),
                                       ("editor /long.txt", "long", True)):
                before = len(vm.windows())
                vm.sh(app + " &")
                gui_wait(vm, before + 1)
                time.sleep(1.5)
                steps = [(f"pointer over {title}", scenario_pointer(vm, title))]
                if scroll:
                    steps.append((f"wheel in {title}", scenario_scroll(vm, title)))
                for name, st in steps:
                    s = summarize(st)
                    results.setdefault(name, []).append(s)
                    print(f"run {run} {name}: gui {s['gui_cpu_pct']:.2f}%, other tasks {s['others_cpu_pct']:.2f}% "
                          f"(busiest {s['busiest_other']}), frames {s['frames']}, damage {s['damage_px']} px/frame", flush=True)
                vm.shot(f"input{run}-{title.split()[0].lower()}.png")
        finally:
            shutdown(vm)
    with open(os.path.join(args.out, args.label + "-input.json"), "w") as f:
        json.dump(results, f, indent=1)


def picture_diff(a, b, top):
    """Pixels that differ between two screendumps below row `top` (the bar shows the time), or None without PIL."""
    try:
        from PIL import Image, ImageChops
    except ImportError:
        return None
    ia, ib = Image.open(a).convert("RGB"), Image.open(b).convert("RGB")
    box = (0, top, ia.width, ia.height)
    d = ImageChops.difference(ia.crop(box), ib.crop(box))
    return sum(1 for px in d.getdata() if px != (0, 0, 0))


def cmd_soak(args):
    """Open, drag, minimize, restore and close a window and maximize/restore another one, --cycles times.
    Afterwards the heap, the window count and the picture must be what they were after the first cycle,
    and the console must show no fault."""
    vm = boot(args, "soak")
    ok = True
    try:
        vm.move(GUI_W - 100, GUI_H - 40)
        open_apps(vm, APPS3)

        missed = []

        def do(what, click, done):
            """Click and wait for the effect. A click without effect is counted and repeated once."""
            for attempt in range(2):
                click()
                end = time.time() + 3
                while time.time() < end:
                    if done():
                        return
                    time.sleep(0.1)
                missed.append(what)
            raise TimeoutError(f"{what}: no effect after two clicks")

        def win(prefix):
            """The window as the display server reports it, once two reads in a row agree: right after a
            drag or a click the guest may not have handled the last events yet."""
            last = None
            for _ in range(40):
                w = next(v for t, v in vm.windows().items() if t.startswith(prefix))
                now = (w.x, w.y, w.w, w.h, w.min, w.max)
                if now == last:
                    return w
                last = now
                time.sleep(0.05)
            return w

        def cycle():
            vm.send("hellogui &\r")
            end = time.time() + 20
            while time.time() < end and not any(t.startswith("Hello") for t in vm.windows()):
                time.sleep(0.1)
            gx, gy = win("Hello").grip()
            vm.drag(gx, gy, gx + 90, gy + 60, steps=12)
            do("minimize", lambda: vm.click(*win("Hello").button(1)), lambda: win("Hello").min)
            do("restore", lambda: vm.click(win("Hello").chip_x, win("Hello").chip_y), lambda: not win("Hello").min)
            vm.click(*win("notes").grip()); time.sleep(0.15)
            do("maximize", lambda: vm.click(*win("notes").button(2)), lambda: win("notes").max)
            do("unmaximize", lambda: vm.click(*win("notes").button(2)), lambda: not win("notes").max)
            # Editor covers the Hello window now: raise it from the bar, then close it
            do("raise", lambda: vm.click(win("Hello").chip_x, win("Hello").chip_y), lambda: list(vm.windows())[-1].startswith("Hello"))
            do("close", lambda: vm.click(*win("Hello").button(0)), lambda: not any(t.startswith("Hello") for t in vm.windows()))
            vm.move(GUI_W - 100, GUI_H - 40)

        def state(name):
            time.sleep(2.5)                         # transitions over, buffers of closed windows freed
            st = vm.stats()
            return st["mem"], len(vm.windows()), vm.shot(f"soak-{name}.png")

        stuck = []

        def cycle_or_recover(k):
            """A step without effect (seen with and without the changes of docs/graphics/compositor-perf.md: input that
            does not arrive) must not end the test: note it, end the Hello app from the shell and go on."""
            try:
                cycle()
            except TimeoutError as e:
                stuck.append(f"cycle {k}: {e}")
                vm.shot(f"soak-stuck-{k}.png")
                print(f"cycle {k}: {e}; state:\n{vm.sh('guiperf wins')}", flush=True)
                vm.button(False)
                for line in vm.sh("cat /proc/tasks").splitlines():
                    p = line.split()
                    if len(p) >= 7 and p[6] == "hellogui":
                        vm.sh(f"kill {p[0]}")
                time.sleep(1.5)
                if any(v.max for v in vm.windows().values()):
                    vm.click(*win("notes").button(2))
                    time.sleep(0.5)
                vm.move(GUI_W - 100, GUI_H - 40)

        cycle()
        mem0, wins0, shot0 = state("first")
        print(f"after cycle 1: heap {mem0['heap_used']} bytes in {mem0['heap_blocks']} blocks, {wins0} windows", flush=True)
        for k in range(2, args.cycles + 1):
            cycle_or_recover(k)
            if k % 20 == 0:
                m = vm.stats()["mem"]
                print(f"cycle {k}: heap {m['heap_used']} bytes in {m['heap_blocks']} blocks", flush=True)
        mem1, wins1, shot1 = state("last")
        diff = picture_diff(shot0, shot1, 30)
        faults = [l for l in vm.all.splitlines() if re.search(r"panic|fault|exception|assert|out of memory", l, re.I)]
        grow = mem1["heap_used"] - mem0["heap_used"]
        print(f"after cycle {args.cycles}: heap {mem1['heap_used']} bytes in {mem1['heap_blocks']} blocks, {wins1} windows")
        print(f"heap change {grow:+d} bytes, blocks {mem1['heap_blocks'] - mem0['heap_blocks']:+d}, "
              f"display server caches hold {mem1.get('cache_bytes', 0)} bytes")
        print(f"picture below the bar: {'not compared (no PIL)' if diff is None else str(diff) + ' pixels differ'}")
        print(f"console: {len(faults)} fault line(s)" + "".join("\n  " + l for l in faults[:10]))
        print(f"clicks without effect (repeated once): {len(missed)} {sorted(set(missed))}")
        # the text cursor of the focused app may be in the other half of its blink: allow a few pixels
        ok = wins1 == wins0 and not faults and mem1.get("cache_bytes", 0) == 0 and abs(grow) < 65536 and (diff is None or diff < 200)
        for line in stuck:
            print("step without effect: " + line)
        print(("SOAK PASSED" if ok else "SOAK FAILED") + (f" ({len(stuck)} of {args.cycles} cycles had a step without effect)" if stuck else ""))
    finally:
        shutdown(vm)
    if not ok:
        raise SystemExit(1)


if __name__ == "__main__":
    main()
