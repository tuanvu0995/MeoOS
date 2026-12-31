#!/usr/bin/env python3
"""What wakes an idle MeoOS desktop: boot it in QEMU, sign in, let it settle, then print the output of the shell
command `wakeups` and the processor time QEMU itself used meanwhile.

    tools/idle-measure.py [build dir] [--seconds N] [--settle N] [--cores N]

The architecture is ARCH (arm64, amd64) and the accelerator ACCEL (hvf for arm64 on a Mac), as in the tests.
The machine has a network card on QEMU's user network, so that the network stack is up."""
import argparse
import os
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tests"))


def cpu_seconds(pid):
    """Processor time of a process so far, from ps: [[hours:]minutes:]seconds."""
    total = 0.0
    for part in subprocess.check_output(["ps", "-o", "time=", "-p", str(pid)], text=True).strip().split(":"):
        total = total * 60 + float(part)
    return total


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("build", nargs="?", default=os.environ.get("BUILD", "build"))
    parser.add_argument("--seconds", type=int, default=30)
    parser.add_argument("--settle", type=int, default=30)
    parser.add_argument("--cores", type=int, default=4)
    args = parser.parse_args()
    os.environ["BUILD"] = args.build
    os.environ["C3_SMP"] = str(args.cores)
    os.environ.pop("C3_KERNEL", None)
    from c3test.vm import Vm

    with tempfile.TemporaryDirectory(prefix="idle-") as out:
        vm = Vm(out)
        if os.environ.get("ACCEL") == "hvf":
            vm.extra_args = ["-accel", "hvf", "-cpu", "host", "-M", "virt,gic-version=3"]
        vm.extra_args += vm.arch.NET_ARGS
        try:
            vm.boot(fresh_disk=True, timeout=240)
            time.sleep(args.settle)
            before, started = cpu_seconds(vm.proc.pid), time.monotonic()
            status, text = vm.sh("wakeups %d" % args.seconds, timeout=args.seconds + 120)
            used, passed = cpu_seconds(vm.proc.pid) - before, time.monotonic() - started
            print(text)
            print("QEMU used %.1f%% of one processor of this computer" % (100 * used / passed))
            return status
        finally:
            vm.cleanup()


if __name__ == "__main__":
    sys.exit(main())
