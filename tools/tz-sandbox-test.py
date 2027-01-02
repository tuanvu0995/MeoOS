#!/usr/bin/env python3
"""QEMU test: every program may read the time zone table, and nothing else was opened (docs/apps/clock.md).

usage: tools/tz-sandbox-test.py [build directory]     (default: build-arm64)

Builds a test image of its own in <build directory>-tz-test (make TESTS=1), boots it on a fresh disk and runs
user/tests/tzcall.c as a system app, as a sandboxed installed app, as a program run by its path (third party)
and as an ordinary user. Exit status 0 when every check passed."""
import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tests"))
from qemu_console import Console  # noqa: E402

build = (sys.argv[1] if len(sys.argv) > 1 else "build-arm64").rstrip("/") + "-tz-test"
if subprocess.run(["make", "SOC=qemu-virt", "BUILD=" + build, "TESTS=1", "-j%s" % os.environ.get("JOBS", "4")],
                  cwd=ROOT, stdout=subprocess.DEVNULL).returncode:
    sys.exit("tz-sandbox: cannot build the test image")
disk = os.path.join(build, "disk-tz.img")
if os.path.exists(disk):
    os.unlink(disk)

failed = 0


def check(name, ok, detail=""):
    global failed
    print(("ok   " if ok else "FAIL ") + name + ("" if ok or not detail else "\n" + detail))
    failed += 0 if ok else 1


def probe(who, command, sandboxed):
    out = vm.run(command)[0]
    want = "reload=-13 old=-13" if sandboxed else "reload=0 old=-22"
    check("%s reads the table and passes the hostile calls" % who, "tzcall: ok" in out and "FAIL" not in out, out)
    check("%s: C3_sys_ctl answers as before (%s)" % (who, want), want in out, out)


vm = Console(os.path.join(ROOT, build, "c3os.elf"), os.path.join(ROOT, disk), log=os.path.join(ROOT, build, "tz-test.log"))
try:
    vm.login()
    probe("a system app", "tzcall", sandboxed=False)
    vm.run("sandbox install tzcall tzc Time Zone Probe")
    listed = vm.run("sandbox list")[0]
    check("the installed copy asks for no permission", "tzc " in listed, listed)
    probe("an installed app", "tzc", sandboxed=True)
    vm.run("cp /data/apps/tzc/app.elf /root/loose.elf")
    probe("a program run by its path (third party)", "/root/loose.elf", sandboxed=True)
    vm.run("useradd ann")
    vm.run("su ann")
    probe("an installed app of an ordinary user", "tzc", sandboxed=True)
    vm.run("exit")
    log = vm.run("dmesg | grep tzc")[0]
    check("reading the table is not a permission denial", "documents denied" not in log and "disk denied" not in log, log)
finally:
    vm.close()
print("FAILED: %d" % failed if failed else "all time zone table tests passed")
sys.exit(1 if failed else 0)
