#!/usr/bin/env python3
"""QEMU test of the player level of C3_sbx_restrict (docs/security/sandbox-design.md, "Restricted processes").

usage: tools/restrict-qemu-test.py [build directory]     (default: build-arm64, or build-amd64)

ARCH=amd64 in the environment tests the amd64 build on QEMU's "q35" machine.

Builds a test image of its own in <build directory>-restrict-test (make TESTS=1 TEST=1 AUDIO=1) and boots it with a
screen (not shown), a sound device that plays nowhere, and the QEMU monitor for the pointer. The program
user/tests/restricttest.c restricts itself and checks what is refused and what still works; this script then
drags the corner of its window, as a user would, and expects it to draw at the new size."""
import json
import os
import re
import socket
import subprocess
import sys
import tempfile
import threading
import time

amd64 = os.environ.get("ARCH") == "amd64"
build = (sys.argv[1] if len(sys.argv) > 1 else "build-amd64" if amd64 else "build-arm64").rstrip("/") + "-restrict-test"
root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
image = os.environ.get("C3_TEST_IMAGE")      # the image of a test round (tools/test-round.py): nothing to build
if image:
    build = image
made = None if image else subprocess.run(
    ["make", "-C", root, f"-j{os.environ.get('JOBS') or os.cpu_count()}", "BUILD=" + build, "TESTS=1", "TEST=1", "AUDIO=1"]
    + (["SOC=qemu-pc"] if amd64 else []),
    capture_output=True, text=True)
if made and made.returncode:
    sys.exit("restrict: cannot build the test image\n" + (made.stdout + made.stderr)[-3000:])
build = build if os.path.isabs(build) else os.path.join(root, build)
log = os.path.join(build, "restrict-test.log")
disk = os.path.join(build, "disk-restrict.img")
with open(disk, "wb") as f:
    f.truncate(64 << 20)
monitor = os.path.join(tempfile.mkdtemp(prefix="restrict"), "qmp")
bus = "pci" if amd64 else "device"      # virtio-*-pci on the PC, virtio-mmio on "virt"
if amd64:
    machine = ["qemu-system-x86_64", "-M", "q35", "-cpu", "max", "-smp", os.environ.get("QEMU_SMP", "1"), "-m", "2G",
               "-kernel", os.path.join(build, "c3os.bin"), "-vga", "none", "-nic", "none"]
else:
    machine = ["qemu-system-aarch64", "-M", "virt,gic-version=2", "-cpu", "cortex-a57", "-smp", os.environ.get("QEMU_SMP", "2"),
               "-m", "128M", "-kernel", os.path.join(build, "c3os.elf"), "-global", "virtio-mmio.force-legacy=false"]
qemu = subprocess.Popen(
    [*machine, "-device", "ramfb", "-device", "virtio-keyboard-" + bus, "-device", "virtio-tablet-" + bus,
     "-drive", f"file={disk},if=none,format=raw,id=hd0", "-device", f"virtio-blk-{bus},drive=hd0",
     "-device", "virtio-rng-" + bus, "-audiodev", "none,id=a0", "-device", f"virtio-sound-{bus},audiodev=a0",
     "-display", "none", "-serial", "stdio", "-monitor", "none", "-qmp", f"unix:{monitor},server=on,wait=off"],
    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
out = bytearray()


def reader():
    while True:
        data = qemu.stdout.read1(4096)
        if not data:
            break
        out.extend(data)


threading.Thread(target=reader, daemon=True).start()


def wait_for(pattern, seconds, start=0):
    end = time.time() + seconds
    while time.time() < end:
        m = re.search(pattern, out[start:].decode(errors="replace"))
        if m:
            return m
        time.sleep(0.05)
    return None


def run(cmd, seconds=20):
    start = len(out)
    qemu.stdin.write((cmd + "\r").encode())
    qemu.stdin.flush()
    wait_for(r"@meoos[^\n]*[#$] *$", seconds, start)
    return out[start:].decode(errors="replace")


def check(name, ok):
    global failed
    print(("ok   " if ok else "FAIL ") + name)
    failed += 0 if ok else 1


failed = 0
try:
    check("boot", bool(wait_for("login:", 40)))
    time.sleep(0.5)
    run("root")
    size = wait_for(r"\[gui\] (\d+)x(\d+) display", 30)
    check("display", bool(size))
    width, height = (int(size.group(1)), int(size.group(2))) if size else (800, 600)
    # root has no desktop: an account is made, signed in on the screen and the program runs as it
    run("useradd tester")
    check("signed in", "session:" not in run("session login tester -n"))
    run("su tester")
    time.sleep(1.5)
    run("echo PLAYME-and-more > /tmp/media.txt")

    q = socket.socket(socket.AF_UNIX)
    q.connect(monitor)
    qf = q.makefile("rw")
    qf.readline()

    def qmp(cmd, **args):
        qf.write(json.dumps({"execute": cmd, "arguments": args}) + "\n")
        qf.flush()
        while "return" not in (answer := json.loads(qf.readline())):
            if "error" in answer:
                raise RuntimeError(answer["error"])

    def move(x, y):
        qmp("input-send-event", events=[{"type": "abs", "data": {"axis": axis, "value": (at * 32768 + 16384) // of}}
                                        for axis, at, of in (("x", x, width), ("y", y, height))])

    def button(down):
        qmp("input-send-event", events=[{"type": "btn", "data": {"down": down, "button": "left"}}])

    qmp("qmp_capabilities")
    start = len(out)
    qemu.stdin.write(b"restricttest /tmp/media.txt &\r")
    qemu.stdin.flush()
    ready = wait_for(r"restricttest: (\d+) checks, (\d+) failed; drag (\d+) (\d+)", 90, start)
    check("restricttest ran to the resize", bool(ready))
    if ready:
        check(f"{ready.group(1)} checks in the process", ready.group(2) == "0")
        # one instance per app: the restricted one is raised by a bare launch and never handed an argument
        first = re.findall(r"launched (-?\d+)", run('winlaunch "restricttest"'))
        check("a launch without an argument reaches the restricted instance", len(first) == 1 and int(first[0]) > 0)
        second = re.findall(r"launched (-?\d+)", run('winlaunch "restricttest /tmp/second-launch"'))
        check("a launch with an argument starts another instance",
              len(second) == 1 and int(second[0]) > 0 and second != first
              and bool(wait_for(r"restricttest: second instance started", 20, start)))
        x, y = int(ready.group(3)), int(ready.group(4))
        time.sleep(0.5)
        move(x, y)
        time.sleep(0.2)
        button(True)
        for step in range(1, 7):
            time.sleep(0.1)
            move(x + 15 * step, y + 10 * step)
        button(False)
        check("the restricted window was resized by its frame and drew again",
              bool(wait_for(r"restricttest: ok +resized to \d+x\d+ and drawn", 20, start)))
    time.sleep(2)
    text = out.decode(errors="replace")
    check("no line says FAIL", " FAIL " not in text[start:])
    check("no crash", "EXCEPTION" not in text and "panic" not in text)
finally:
    qemu.kill()
    with open(log, "wb") as f:
        f.write(out)
print("restrict: all checks passed" if not failed else f"restrict: {failed} FAILED (see {log})")
sys.exit(1 if failed else 0)
