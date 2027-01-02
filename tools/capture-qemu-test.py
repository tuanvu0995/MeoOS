#!/usr/bin/env python3
"""QEMU test of the capture permission and of what a capture must never show (sdk/include/win.h, "Capture").

usage: tools/capture-qemu-test.py [build directory] [--venus]     (default: build-arm64)

Builds a test image in the build directory (make TESTS=1). --venus runs the capture calls again while a
composer draws the screen (docs/graphics/gpu-compositor.md): it needs a QEMU with Venus (MAC_TEST_QEMU or QEMU) and
opens a window on the host. The probe is the C program
user/tests/captest.c, whose manifest asks for Screen Recording: in the system image it is a system app; the
same program is packaged as an app of the OS vendor (signed with the build's test vendor key) and of a third
party, and, with an empty manifest, as an ordinary third-party app. One machine; the disk image and the log
are removed when everything passed."""
import os
import re
import struct
import subprocess
import sys
import threading
import time
import hostsdk  # noqa: F401  (SDKROOT on macOS)

root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(root, "tools"))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'sdk', 'tools'))   # the SDK's tools
import c3pkg  # noqa: E402

venus = "--venus" in sys.argv
args_ = [a for a in sys.argv[1:] if a != "--venus"]
build = (args_[0] if args_ else "build-arm64").rstrip("/")
out_dir = build if os.path.isabs(build) else os.path.join(root, build)
jobs = os.environ.get("JOBS", "4")
for args in (["-C", root, "BUILD=" + build, "TEST=1", "TESTS=1"],
             ["-C", os.path.join(root, "senfs"), "tool", "BUILD=" + os.path.join(out_dir, "senfs-host")]):
    made = subprocess.run(["make", "-j" + jobs, *args], capture_output=True, text=True)
    if made.returncode:
        sys.exit("capture: cannot build\n" + (made.stdout + made.stderr)[-3000:])
senfs = os.path.join(out_dir, "senfs-host", "senfs")
disk = os.path.join(out_dir, "disk-capture.img")
log = os.path.join(out_dir, "capture-test.log")

# ---- the packages ----
program = open(os.path.join(out_dir, "sysimg", "captest.elf"), "rb").read()
note = struct.pack("<III8s", 5, 16, 1, b"c3os")
assert program.count(note) == 1, "the manifest of captest was not found"
at = program.index(note) + len(note) + 4                    # version and size, then the requested permissions
ordinary = program[:at] + bytes(4) + program[at + 4:]


def package(app_id, elf, key):
    conf = {"id": app_id, "name": "Test " + app_id, "version": "1.0.0"}
    path = os.path.join(out_dir, app_id + ".c3pkg")
    with open(path, "wb") as f:
        f.write(c3pkg.pack(conf, [("app.elf", elf)], c3pkg.load_seed(os.path.join(out_dir, "keys", key))))
    subprocess.run([senfs, "put", disk, path, "/data/inbox/%s.c3pkg" % app_id, "--parents"], check=True,
                   stdout=subprocess.DEVNULL)


if os.path.exists(disk):
    os.remove(disk)                                         # the test's own image of the last run
subprocess.run([senfs, "mkfs", disk, "--create", "64M"], check=True, stdout=subprocess.DEVNULL)
package("plain", ordinary, "pkg-test.key")                  # an ordinary app
package("asks", program, "pkg-test.key")                    # a third party that asks for the screen
package("meo-shot", program, "pkg-test-vendor.key")         # the vendor's, to be granted it

# ---- the machine ----
qemu = subprocess.Popen(
    ["qemu-system-aarch64", "-M", "virt,gic-version=2" + (",highmem-ecam=off" if venus else ""),
     "-cpu", "cortex-a57", "-smp", "4", "-m", "1G" if venus else "256M",
     "-kernel", os.path.join(out_dir, "c3os.elf"),
     *(["-device", "virtio-gpu-gl-pci,hostmem=256M,blob=true,venus=true", "-display", "cocoa,gl=es"] if venus
       else ["-device", "ramfb", "-display", "none"]),
     "-device", "virtio-keyboard-device",
     "-device", "virtio-tablet-device", "-global", "virtio-mmio.force-legacy=false",
     "-drive", f"file={disk},if=none,format=raw,id=hd0", "-device", "virtio-blk-device,drive=hd0",
     "-device", "virtio-rng-device", "-serial", "stdio", "-monitor", "none"],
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


def wait_for(pattern, seconds, start=0):
    end = time.time() + seconds
    while time.time() < end:
        m = re.search(pattern, out[start:].decode(errors="replace"))
        if m:
            return m
        time.sleep(0.05)
    return None


def run(cmd, seconds=60):
    """Type a command and return what it printed up to the next prompt."""
    start = len(out)
    qemu.stdin.write((cmd + "\r").encode())
    qemu.stdin.flush()
    wait_for(r"@meoos[^\n]*[#$] *$", seconds, start)
    return out[start:].decode(errors="replace").replace("\r", "")


def check(name, ok, detail=""):
    global failed
    print(("ok   " if ok else "FAIL ") + name + (("\n     " + detail.strip().replace("\n", "\n     ")) if not ok and detail else ""),
          flush=True)
    failed += 0 if ok else 1


def result(text, what):
    m = re.search(r"^R %s (-?\d+)" % what, text, re.M)
    return int(m.group(1)) if m else None


DENIED, LOCKED = -2, -5
try:
    check("boot", bool(wait_for("login:", 90)))
    time.sleep(0.5)
    run("root")
    check("display", bool(wait_for(r"\[gui\] \d+x\d+ display", 60)))
    run("useradd tester")
    text = run("session login tester -n")
    check("a user is signed in", "not possible" not in text, text)
    time.sleep(1)
    if venus:
        run("composer mode windows")
        run("composetest run 600 &")
        time.sleep(3)
        text = run("composer status")
        check("a composer draws the screen", ": composing" in text, text)

    text = run("pkg install /data/inbox/plain.c3pkg; echo RC=$?")
    check("install the ordinary app", "RC=0" in text, text)
    text = run("pkg install /data/inbox/asks.c3pkg; echo RC=$?")
    check("2. install a third-party app that asks for screen capture", "RC=0" in text, text)
    text = run("pkg install /data/inbox/meo-shot.c3pkg; echo RC=$?")
    check("install the vendor's app", "RC=0" in text, text)

    run("su tester")
    text = run("plain try")
    check("1. an ordinary app is refused", result(text, "screen") == DENIED and result(text, "targets") == DENIED, text)
    text = run("meo-shot try")
    check("3. the vendor's app without a grant is refused", result(text, "screen") == DENIED, text)
    text = run("asks try")
    check("2. ... without a grant it is refused", result(text, "screen") == DENIED, text)
    run("exit")
    text = run("sandbox allow asks screen tester; echo RC=$?")
    check("2. grant screen capture to the third-party app", "RC=0" in text, text)
    run("su tester")
    start = len(out)
    text = run("asks try; sleep 1; wininfo")
    check("2. ... and it is allowed", result(text, "screen") == 0 and result(text, "targets") == 0, text)
    check("... with the screen sign in the top bar", re.search(r"^sign kind=2 ", text, re.M) is not None, text)
    time.sleep(3)
    text = run("captest try; wininfo")
    check("a system app lights no sign", re.search(r"^sign kind=2 ", text, re.M) is None, text)
    run("exit")
    text = run("sandbox deny asks screen tester; echo RC=$?")
    check("2. the grant is taken back", "RC=0" in text, text)
    run("su tester")
    text = run("asks try")
    check("2. ... and it is refused again", result(text, "screen") == DENIED, text)
    run("exit")
    text = run("sandbox allow meo-shot screen tester; echo RC=$?")
    check("grant screen capture to the vendor's app", "RC=0" in text, text)
    run("su tester")
    text = run("meo-shot try")
    check("3. the vendor's app that was granted capture is allowed",
          result(text, "screen") == 0 and result(text, "targets") == 0, text)
    text = run("captest try")
    check("a system app is allowed", result(text, "screen") == 0 and result(text, "targets") == 0, text)
    m = re.search(r"bell=(\d+),(\d+)", run("wininfo"))
    text = run("captest bell %s %s" % (m[1], m[2]) if m else "captest bell 0 0")
    check("a picture of the screen has the bell of the top bar", (result(text, "bell") or 0) > 20, text)
    text = run("captest privacy")
    check("privacy: private and trusted windows never appear; a covered window comes out whole",
          "captest: 0 failed" in text, text)

    if venus:                                               # before the lock: behind it only the CPU draws
        run("exit")
        text = run("composer status")
        check("the composer still draws the screen", ": composing" in text, text)
        run("su tester")
    run("exit")
    text = run("session lock; echo RC=$?")
    check("the screen is locked", "RC=0" in text, text)
    run("su tester")
    for n, (who, app) in enumerate((("an ordinary app", "plain"), ("the granted vendor's app", "meo-shot"),
                                     ("a system app", "captest"))):
        text = run(app + " try")
        check("4. locked screen: %s is refused" % who,
              result(text, "screen") in (DENIED, LOCKED) and result(text, "targets") in (DENIED, LOCKED), text)
    run("exit")
finally:
    qemu.kill()
    qemu.wait()
for path in [disk] + [os.path.join(out_dir, p + ".c3pkg") for p in ("plain", "asks", "meo-shot")] + ([] if failed else [log]):
    if os.path.exists(path):
        os.remove(path)
print("capture: %d failed%s" % (failed, " (console: %s)" % log if failed else ""))
sys.exit(1 if failed else 0)
