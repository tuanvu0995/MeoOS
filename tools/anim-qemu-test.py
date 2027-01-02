#!/usr/bin/env python3
"""QEMU test of window transitions against what must interrupt them (docs/ui/animations.md, "Test").

usage: tools/anim-qemu-test.py [build directory]        (default: build-arm64)

Needs a QEMU with Venus (MAC_TEST_QEMU or QEMU) and opens a window on the host. Builds a test image
(make TEST=1 TESTS=1), signs a user in, attaches the CPU composer of user/tests/composetest.c and runs
"animtest" (gui/anim_gtest.c) for every change and prompt, typing the keys it asks for through the monitor. It
runs the same again in part with the kernel copying the composer's frames ("composer copy on"). The disk image,
the monitor socket and the log are removed when everything passed."""
import os
import re
import socket
import subprocess
import sys
import tempfile
import threading
import time

root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
build = (sys.argv[1] if len(sys.argv) > 1 else "build-arm64").rstrip("/")
out_dir = build if os.path.isabs(build) else os.path.join(root, build)
jobs = os.environ.get("JOBS", "4")
for args in (["-C", root, "BUILD=" + build, "TEST=1", "TESTS=1"],
             ["-C", os.path.join(root, "senfs"), "tool", "BUILD=" + os.path.join(out_dir, "senfs-host")]):
    made = subprocess.run(["make", "-j" + jobs, *args], capture_output=True, text=True)
    if made.returncode:
        sys.exit("anim: cannot build\n" + (made.stdout + made.stderr)[-3000:])
disk = os.path.join(out_dir, "disk-anim.img")
log = os.path.join(out_dir, "anim-test.log")
if os.path.exists(disk):
    os.remove(disk)                                         # the test's own image of the last run
subprocess.run([os.path.join(out_dir, "senfs-host", "senfs"), "mkfs", disk, "--create", "64M"], check=True,
               stdout=subprocess.DEVNULL)
monitor_path = os.path.join(tempfile.mkdtemp(), "mon")      # a socket's path has to be short

qemu = subprocess.Popen(
    [os.environ.get("QEMU", "qemu-system-aarch64"), "-M", "virt,gic-version=2,highmem-ecam=off",
     "-cpu", "cortex-a57", "-smp", "4", "-m", "1G", "-kernel", os.path.join(out_dir, "c3os.elf"),
     "-device", "virtio-gpu-gl-pci,hostmem=256M,blob=true,venus=true", "-display", "cocoa,gl=es",
     "-device", "virtio-keyboard-device", "-device", "virtio-tablet-device",
     "-global", "virtio-mmio.force-legacy=false",
     "-drive", f"file={disk},if=none,format=raw,id=hd0", "-device", "virtio-blk-device,drive=hd0",
     "-device", "virtio-rng-device", "-serial", "stdio", "-monitor", f"unix:{monitor_path},server,nowait"],
    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
out = bytearray()
failed = 0


def reader():
    while True:
        data = qemu.stdout.read1(4096)
        if not data:
            break
        out.extend(data)
        with open(log, "ab") as f:
            f.write(data)


open(log, "wb").close()
threading.Thread(target=reader, daemon=True).start()
monitor = None


def key(name):
    monitor.sendall(("sendkey %s\n" % name).encode())


def wait_for(pattern, seconds, start=0):
    end = time.time() + seconds
    while time.time() < end:
        m = re.search(pattern, out[start:].decode(errors="replace"))
        if m:
            return m
        time.sleep(0.05)
    return None


def run(cmd, seconds=90):
    """Type a command, press the keys it asks for, and return what it printed up to the next prompt."""
    start = len(out)
    qemu.stdin.write((cmd + "\r").encode())
    qemu.stdin.flush()
    end, typed, escaped = time.time() + seconds, False, False
    while time.time() < end:
        text = out[start:].decode(errors="replace").replace("\r", "")
        if "animtest: type" in text and not typed:
            key("a")
            typed = True
        if "animtest: escape" in text and not escaped:
            key("esc")
            escaped = True
        if re.search(r"@meoos[^\n]*[#$] *$", text):
            break
        time.sleep(0.05)
    return out[start:].decode(errors="replace").replace("\r", "")


def check(name, ok, detail=""):
    global failed
    print(("ok   " if ok else "FAIL ") + name +
          (("\n     " + detail.strip().replace("\n", "\n     ")) if not ok and detail else ""), flush=True)
    failed += 0 if ok else 1


def animtest(args):
    text = run("animtest " + args)
    check(args, "animtest done, 0 failed" in text, text)


def composer(mode):
    run("composer reset")
    run("composetest %s 900 &" % mode)
    time.sleep(2)
    text = run("composer status")
    check("a composer draws the screen (%s)" % mode, ": composing" in text, text)


try:
    check("boot", bool(wait_for("login:", 90)))
    for _ in range(100):
        if os.path.exists(monitor_path):
            break
        time.sleep(0.05)
    monitor = socket.socket(socket.AF_UNIX)
    monitor.connect(monitor_path)
    time.sleep(0.5)
    run("root")
    check("display", bool(wait_for(r"\[gui\] \d+x\d+ display", 60)))
    run("useradd tester")
    text = run("session login tester -n")
    check("a user is signed in", "not possible" not in text, text)
    time.sleep(1)
    run("composer mode scene")

    composer("animdie")                                     # ends itself at the first transition
    animtest("gone maximize")
    time.sleep(1)
    composer("animslow")
    animtest("gone open")
    time.sleep(6)                                           # the slow one ends by itself

    composer("run")
    for change in ("open", "close", "minimize", "restore", "maximize", "unmaximize"):
        for prompt in ("lock", "admin", "permission"):
            animtest("%s %s" % (change, prompt))
    animtest("close-during")
    animtest("resize-during")
    animtest("off")
    animtest("many")
    text = run("composer status")
    check("the composer is still there and never failed", ", 0 failures" in text, text)

    run("composer copy on")
    time.sleep(1)
    for args in ("maximize lock", "minimize admin", "open permission", "close-during"):
        animtest(args)
    text = run("composer status")
    check("the kernel copied frames", bool(re.search(r"[1-9]\d* frames copied", text)), text)
    text = run("composer check")
    check("copied: the screen is the display server's picture", "screen shows" in text, text)
    check("no crash", "PANIC" not in out.decode(errors="replace"))
finally:
    qemu.kill()
    qemu.wait()
    if os.path.exists(monitor_path):
        os.remove(monitor_path)
    os.rmdir(os.path.dirname(monitor_path))

print("anim: %d failed" % failed)
if not failed:
    os.remove(disk)
    os.remove(log)
sys.exit(1 if failed else 0)
