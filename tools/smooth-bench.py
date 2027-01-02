#!/usr/bin/env python3
"""How smooth MeoOS is under load: frame pacing of a full-screen app, sleep accuracy and scheduling latency, with and
without a background CPU hog (docs/kernel/scheduler.md, "Measuring").
    tools/smooth-bench.py [build dir] [--cores N] [--seconds N] [--work US] [--trace FILE]
The build must be a TESTS=1 one (it runs user/tests/gameload.c). Boots the build in QEMU like the tests (ARCH, ACCEL),
signs in, lets the desktop settle and prints one "smooth:" line per figure:
    idle        QEMU's processor time while the desktop idles, and the kernel heap in use
    sleep       how late sleeps of 100 us and 1 ms and the periods of a 60 Hz absolute-time loop wake
    game        gameload frames: the time between frames that were shown, alone and next to `gameload hog`
                (one computing thread per core), and the scheduling latency (/proc/schedlat) meanwhile
    lockstat    the longest kernel lock holds, in a LOCKSTAT=1 build
With --trace FILE and a TRACE=1 build, /proc/trace after the loaded game run is written to FILE as a Chrome trace
(tools/trace-chrome.py). Figures from QEMU say what changed, not what a real machine does (docs/graphics/frame-timing.md)."""
import argparse
import os
import re
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tests"))
sys.path.insert(0, str(Path(__file__).resolve().parent))


def cpu_seconds(pid):
    total = 0.0
    for part in subprocess.check_output(["ps", "-o", "time=", "-p", str(pid)], text=True).strip().split(":"):
        total = total * 60 + float(part)
    return total


def schedlat(vm):
    """{class: [bucket counts]} from /proc/schedlat"""
    rows = {}
    for line in vm.out("cat /proc/schedlat").splitlines():
        f = line.split()
        if f and f[0].startswith("prio"):
            rows[f[0]] = [int(x) for x in f[5:]]
    return rows


def bound(h, share):
    """Upper end in us of the bucket that holds `share` of the counts"""
    total = sum(h)
    want, seen = total * share, 0
    for i, n in enumerate(h):
        seen += n
        if seen >= want and total:
            return (1 << i) - 1 if i else 0
    return 0


def schedlat_report(before, after, label):
    for cls in sorted(after):
        h = [a - b for a, b in zip(after[cls], before.get(cls, [0] * len(after[cls])))]
        if sum(h) < 20:
            continue
        top = max((i for i, n in enumerate(h) if n), default=0)
        print("smooth: %s schedlat %-11s n=%d p50<=%d p99<=%d p99.9<=%d worst<%d" % (
            label, cls, sum(h), bound(h, 0.5), bound(h, 0.99), bound(h, 0.999), 1 << top), flush=True)


def figures(text, label):
    for line in text.splitlines():
        if re.match(r"(frame_interval|loop_interval|late_\w+) n=", line):
            print("smooth: %s %s" % (label, line.strip()), flush=True)
        elif line.startswith("gameload frames:"):
            print("smooth: %s %s" % (label, line[len("gameload frames: "):].strip()), flush=True)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("build", nargs="?", default=os.environ.get("BUILD", "build"))
    p.add_argument("--cores", type=int, default=int(os.environ.get("C3_SMP", "4")))
    p.add_argument("--seconds", type=int, default=10)
    p.add_argument("--work", type=int, default=4000, help="computing per frame of the game, us")
    p.add_argument("--settle", type=int, default=20)
    p.add_argument("--trace", help="write a Chrome trace of the loaded game run here (TRACE=1 build)")
    args = p.parse_args()
    os.environ["BUILD"] = args.build
    os.environ["C3_SMP"] = str(args.cores)
    os.environ.pop("C3_KERNEL", None)
    from c3test.vm import Vm
    with tempfile.TemporaryDirectory(prefix="smooth-") as out:
        vm = Vm(out)
        if os.environ.get("ACCEL") == "hvf":
            vm.extra_args = ["-accel", "hvf", "-cpu", "host", "-M", "virt,gic-version=3"]
        try:
            vm.boot(fresh_disk=True, timeout=240)
            vm.sign_in()
            time.sleep(args.settle)
            print("smooth: cores=%d build=%s" % (args.cores, args.build), flush=True)
            before, started = cpu_seconds(vm.proc.pid), time.monotonic()
            time.sleep(10)
            used = cpu_seconds(vm.proc.pid) - before
            mem = vm.meminfo()
            print("smooth: idle qemu_cpu=%.1f%% heap_used_kb=%d" % (100 * used / (time.monotonic() - started),
                                                                    mem.get("MemUsed", 0)), flush=True)
            figures(vm.out("gameload sleep 300", timeout=120), "sleep")
            for hog in (False, True):
                label = "game+hog" if hog else "game"
                if hog:
                    vm.sh("gameload hog %d %d &" % (args.cores, args.seconds + 6))
                    time.sleep(2)
                s0 = schedlat(vm)
                text = vm.out("gameload frames %d %d" % (args.seconds, args.work), timeout=args.seconds + 60)
                figures(text, label)
                schedlat_report(s0, schedlat(vm), label)
                if hog and args.trace:
                    status, trace = vm.sh("cat /proc/trace", timeout=120)
                    if status == 0:
                        import importlib
                        conv = importlib.import_module("trace-chrome")
                        with open(args.trace, "w") as f:
                            f.write(conv.convert(trace.splitlines()))
                        print("smooth: trace written to %s" % args.trace, flush=True)
                if hog:
                    time.sleep(6)
            status, text = vm.sh("cat /proc/lockstat")
            if status == 0:
                sites = [l.split() for l in text.splitlines() if l.startswith("site ")]
                sites.sort(key=lambda f: -int(f[2]))
                holds = next((l for l in text.splitlines() if l.startswith("holds")), "")
                h = [int(x) for x in holds.split()[1:]]
                print("smooth: lockstat holds n=%d p99<=%d p99.9<=%d worst<%d" % (
                    sum(h), bound(h, 0.99), bound(h, 0.999), 1 << max((i for i, n in enumerate(h) if n), default=0)))
                names = vm.symbolize([int(f[1], 16) for f in sites[:6]])
                for f in sites[:6]:
                    print("smooth: lockstat site %s max=%sus >=16us:%s >=50us:%s" % (
                        names.get(int(f[1], 16), f[1]), f[2], f[3], f[4]), flush=True)
            return 0
        finally:
            vm.cleanup()


if __name__ == "__main__":
    sys.exit(main())
