#!/usr/bin/env python3
"""Test of "windows are limited by memory only" (docs/graphics/gui.md, "How many windows"), with the test program
user/tests/winmany.c: many windows in one process, closing them in a shuffled order, killing a program that
has many, waiting on a window while it closes, the memory budget of an app and the reserve of the system.
Then the dock with more than 32 open apps (docs/ui/dock.md): every one is reachable through "+N".

usage: python3 tools/window-limit-test.py [--dir DIR] [--measure] [--per N] BUILD

BUILD is a test image (`make SOC=qemu-virt TEST_IMAGE=1 BUILD=<dir>`). --measure prints, with 1, 12 and 64
windows, the memory in use, the wake-ups of the display server in ten idle seconds and the time of a frame while
a window is dragged; --per N opens at most N windows in one process (8 on an older system). The machine's disk
lies in DIR and is removed at the end."""
import argparse
import os
import re
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tests"))
from c3test.vm import Vm  # noqa: E402

failed = []


def check(name, ok, detail=""):
    print(("ok   " if ok else "FAIL ") + name + ("" if ok or not detail else f"\n     {detail}"), flush=True)
    if not ok:
        failed.append(name)


def start(vm, args, timeout=60):
    """Start winmany in the background; returns (pid, how many windows it holds)."""
    mark = vm.mark()
    out = vm.sh(f"winmany {args} &")[1]
    pid = int(re.search(r"\[(\d+)\]", out).group(1))
    got = vm.expect(r"winmany held (\d+)", timeout, mark=mark)
    time.sleep(0.5)
    return pid, int(got.group(1))


def stop(vm, pid):
    vm.sh(f"kill {pid}", ok=True)
    end = time.time() + 30
    while not vm.ended(pid) and time.time() < end:
        time.sleep(0.2)
    time.sleep(0.5)


def count(vm):
    return int(re.search(r"mem windows=(\d+)", vm.out("guiperf", timeout=60)).group(1))


def run_mode(vm, args, timeout=120):
    mark = vm.mark()
    vm.send(f"winmany {args}\r")
    vm.expect(r"winmany done", timeout, mark=mark)
    time.sleep(0.5)
    got = vm.since(mark).replace("\r", "")
    for ok, name in re.findall(r"winmany (ok|FAIL) ([^\n]*)", got):
        check(f"{args.split()[0]}: {name}", ok == "ok")


def measure(vm, per):
    for n in (1, 12, 64):
        pids, left = [], n
        while left:
            pid, got = start(vm, f"hold {min(left, per) if per else left} 200 140")
            pids.append(pid)
            left -= got
            if not got:
                break
        if left:
            print(f"measure n={n}: only {n - left} windows could be opened")
        time.sleep(3)
        vm.out("guiperf reset")
        time.sleep(10)
        idle = vm.out("guiperf", timeout=60)
        used = vm.meminfo()["MemUsed"]
        top = vm.windows()[-1]
        vm.out("guiperf reset", timeout=60)
        x, y = top.x + top.w // 2, top.y + top.top // 2
        vm.move(x, y)
        vm.button(True)
        for i in range(60):
            vm.move(x + 80 - abs(i % 40 - 20) * 8, y + (i % 10) * 6)
            time.sleep(0.02)
        vm.button(False)
        time.sleep(1)
        busy = vm.out("guiperf", timeout=60)
        figure = lambda text, key: re.search(rf"\b{key}=(\d+)", text).group(1)
        print(f"measure n={n}: windows={figure(idle, 'windows')} idle_wakeups_10s={figure(idle, 'wakeups')} "
              f"heap_used={figure(idle, 'heap_used')} window_bytes={figure(idle, 'window_bytes')} "
              f"drag frames={figure(busy, 'frames')} ft_avg_us={figure(busy, 'ft_avg_us')} "
              f"ft_p95_us={figure(busy, 'ft_p95_us')} ft_max_us={figure(busy, 'ft_max_us')}")
        print(f"   memory used: {used} kB")
        for pid in pids:
            stop(vm, pid)


MANY_APPS = 36          # with the kept apps of a fresh disk, well past the old limit of 32 and a screen of rows


def put_program(vm, elf, path):
    """Write a program to the guest's disk through the console, which needs no network."""
    data = Path(elf).read_bytes()
    vm.sh(f"echo -n > {path}", ok=True)
    for at in range(0, len(data), 48):
        vm.sh("echo -e -n '%s' >> %s" % ("".join(f"\\x{b:02x}" for b in data[at:at + 48]), path), ok=True)
    vm.sh(f"chmod 755 {path}", ok=True)


def dock_many(vm, elf):
    """A program run from a file is an app of its own for every path (file-<hash>): each copy of winmany
    here is one app with one window."""
    vm.out("settings set dock.hide 0")
    put_program(vm, elf, "/tmp/app00")
    pids = []
    for i in range(MANY_APPS):
        if i:
            vm.sh(f"cp /tmp/app00 /tmp/app{i:02}", ok=True)
            vm.sh(f"chmod 755 /tmp/app{i:02}", ok=True)
        mark = vm.mark()
        out = vm.sh(f"/tmp/app{i:02} hold 1 &")[1]
        pids.append(int(re.search(r"\[(\d+)\]", out).group(1)))
        vm.expect(r"winmany held 1", 30, mark=mark)
    time.sleep(1)
    wins, info = vm.wininfo()
    last = wins[-1]                                     # the newest window: of the last app behind "+N"
    shown = info["chips"]
    check("dock: not every app has a cell of its own", len(shown) < MANY_APPS, str(len(shown)))
    x, y = shown[-1][1]
    more = (x + 40, y)                                  # "+N" follows the last app cell

    def state():
        return next(w for w in vm.windows() if w.id == last.id)

    def minimise():
        vm.click(*state().minimize)
        time.sleep(0.5)
        check("dock: the last app's window is minimised", state().minimized)

    def open_list():
        vm.click(*more)
        time.sleep(0.5)

    minimise()
    open_list()
    for _ in range(MANY_APPS + 4 - len(shown)):         # one press for every app behind "+N"
        vm.key("down")
    vm.key("ret")
    time.sleep(0.5)
    check("dock: the keys reach the last app behind +N", not state().minimized and state().focus)

    minimise()
    open_list()
    vm.scroll(more[0] - 40, more[1] - 120, -MANY_APPS)
    time.sleep(0.5)
    vm.click(more[0] - 40, more[1] - 20 - 40)           # the last row, above the "more below" row
    time.sleep(0.5)
    check("dock: the wheel and a click reach the last app behind +N", not state().minimized and state().focus,
          str(state()))
    for pid in pids:
        stop(vm, pid)
    vm.out("settings set dock.hide 1")


def tests(vm):
    base = count(vm)
    run_mode(vm, "churn 200", timeout=300)
    check("churn: no window is left", count(vm) == base)
    run_mode(vm, "waiter 100")
    check("waiter: no window is left", count(vm) == base)

    heap = vm.heap()
    pid, got = start(vm, "hold 500", timeout=200)
    check("500 windows in one process", got == 500, str(got))
    stop(vm, pid)
    check("killing it takes all of them away", count(vm) == base)
    pid, got = start(vm, "hold 500", timeout=200)
    stop(vm, pid)
    check("the kernel heap does not grow with windows that are gone", vm.heap()[0] <= heap[0] + 65536,
          f"{heap} {vm.heap()}")

    pid, got = start(vm, "fill 780 520", timeout=200)
    check("large windows are refused at the app's budget", 12 < got, str(got))
    print(f"     budget: {got} windows of 780x520, {got * 780 * 520 * 4 >> 20} MB of pixels")
    notes = vm.out("notify list", timeout=30)
    check("the user is told once", len(re.findall("Not enough memory", notes)) == 1, notes)
    mark = vm.mark()
    pid2, got2 = start(vm, "hold 3 780 520")
    check("a second process of the same program shares the budget", got2 == 0, str(got2))
    stop(vm, pid2)
    stop(vm, pid)
    pid, again = start(vm, "hold 20 780 520", timeout=60)
    check("after it ends the windows open again", again == min(got, 20), f"{again} of {got}")
    stop(vm, pid)

    # MemAvailable is what lies above the reserve, which grows with the machine's memory: MemFree would ask for more
    free_kb = vm.meminfo()["MemAvailable"]
    hogs, rest = [], free_kb - 24 * 1024            # leave room for fewer than the 50 windows asked for next
    while rest > 1024:
        take = min(rest, 100 * 1024)
        hog, held = start(vm, f"hog {take}", timeout=200)
        hogs.append(hog)
        rest -= take
    pid, got = start(vm, "hold 50 780 520", timeout=100)
    check("at the system's reserve a window is refused, nothing hangs or crashes", got < 50, f"{got}, free {free_kb}")
    check("the console still answers", "windows=" in vm.out("guiperf", timeout=60))
    stop(vm, pid)
    for hog in hogs:
        stop(vm, hog)
    pid, got = start(vm, "hold 5 780 520")
    check("and with the memory back they open", got == 5, str(got))
    stop(vm, pid)
    check("nothing is left", count(vm) == base)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--dir", help="where the disk goes (default: a temporary folder)")
    parser.add_argument("--measure", action="store_true")
    parser.add_argument("--per", type=int, default=0)
    parser.add_argument("build")
    args = parser.parse_args()
    out = Path(args.dir or tempfile.mkdtemp(prefix="window-limit-"))
    out.mkdir(parents=True, exist_ok=True)
    vm = Vm(str(out), kernel=str(Path(args.build) / "c3os.elf"), name="winlimit")
    vm.disk_mb = 256
    try:
        vm.boot(fresh_disk=True, timeout=90)
        vm.need_hooks()
        vm.sign_in()
        time.sleep(2)
        if args.measure:
            measure(vm, args.per)
        else:
            tests(vm)
            dock_many(vm, Path(args.build) / "sysimg" / "winmany.elf")
    finally:
        vm.stop()
        vm.cleanup()
        for disk in out.glob("winlimit*.img"):
            os.unlink(disk)
    print(f"window-limit-test: {len(failed)} failed")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
