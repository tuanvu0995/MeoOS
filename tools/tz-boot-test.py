#!/usr/bin/env python3
"""Check the time zone table of a built image in QEMU: the `tz` command against known answers.

usage: tools/tz-boot-test.py [build directory]      (default: build-arm64; needs `make BUILD=<dir>` first)

Boots the ARM64 kernel without a window on a fresh disk, logs in as root on the serial console and runs
`tz` for a few zones at fixed UTC instants (docs/apps/clock.md). The expected lines were worked out with
Python's zoneinfo for tzdata 2026f. TZ_TEST_PORT (default 54310, and the next port) is forwarded to the
guest's ssh and http ports on 127.0.0.1 only because the machine is started the usual way; nothing connects.
TZ_TEST_CONSOLE=<file> saves the console output. One boot, about 20 seconds."""
import os
import subprocess
import sys
import tempfile
import threading
import time

build = sys.argv[1] if len(sys.argv) > 1 else "build-arm64"
port = int(os.environ.get("TZ_TEST_PORT", "54310"))

CASES = [   # command, text its output must contain
    ("tz Asia/Ho_Chi_Minh 1798098000", "Thu 2026-12-24 14:40:00 +07 (UTC+07:00)"),
    ("tz Europe/Berlin 1782900000", "Wed 2026-07-01 12:00:00 CEST (UTC+02:00, daylight saving)"),
    ("tz Europe/Berlin 1798098000", "Thu 2026-12-24 08:40:00 CET (UTC+01:00)"),
    ("tz America/New_York 1782900000", "Wed 2026-07-01 06:00:00 EDT (UTC-04:00, daylight saving)"),
    ("tz America/New_York 1798098000", "Thu 2026-12-24 02:40:00 EST (UTC-05:00)"),
    ("tz Asia/Kathmandu 1798098000", "Thu 2026-12-24 13:25:00 +0545 (UTC+05:45)"),
    ("tz Asia/Saigon 1798098000", "Thu 2026-12-24 14:40:00 +07 (UTC+07:00)"),         # a link that is kept
    ("tz Mars/Olympus 1798098000", "tz: unknown time zone 'Mars/Olympus' (tzdata 2026f)"),
    ("tz US/Pacific 1798098000", "tz: unknown time zone 'US/Pacific'"),                # a legacy link, left out
    ("tz Europe/Berlin 12x", "usage: tz"),
    ("tz", "usage: tz"),
]

work = tempfile.mkdtemp(prefix="c3os-tz-test-")
disk = os.path.join(work, "disk.img")
with open(disk, "wb") as f:
    f.truncate(64 << 20)
qemu = subprocess.Popen(
    ["qemu-system-aarch64", "-M", "virt,gic-version=2", "-cpu", "cortex-a57", "-m", "128M",
     "-kernel", os.path.join(build, "c3os.elf"), "-device", "ramfb", "-device", "virtio-keyboard-device",
     "-device", "virtio-tablet-device", "-global", "virtio-mmio.force-legacy=false",
     "-drive", f"file={disk},if=none,format=raw,id=hd0", "-device", "virtio-blk-device,drive=hd0",
     "-netdev", f"user,id=n0,hostfwd=tcp:127.0.0.1:{port}-:22,hostfwd=tcp:127.0.0.1:{port + 1}-:80",
     "-device", "virtio-net-device,netdev=n0", "-device", "virtio-rng-device",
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


def wait_for(text, seconds, start=0):
    end = time.time() + seconds
    while time.time() < end:
        if text.encode() in out[start:]:
            return True
        time.sleep(0.05)
    return False


def send(text):
    qemu.stdin.write(text.encode())
    qemu.stdin.flush()


failed = 0


def check(name, ok, detail=""):
    global failed
    print(("ok   " if ok else "FAIL ") + name + ("" if ok or not detail else "\n     " + detail.strip()[-300:]))
    failed += not ok


try:
    check("boot", wait_for("login:", 90), out.decode(errors="replace")[-400:])
    send("root\r")
    check("login", wait_for("root@", 20))
    for number, (cmd, want) in enumerate(CASES):
        start = len(out)
        mark = "tz-done-%d" % number
        send("%s; echo %s\r" % (cmd, mark))
        wait_for("\n" + mark, 20, start)
        text = out[start:].decode(errors="replace")
        check(cmd or "tz", want in text, text)
    text = out.decode(errors="replace")
    check("no exception on the console", "EXCEPTION" not in text and "panic" not in text.lower())
finally:
    qemu.kill()
    qemu.wait()
    if os.environ.get("TZ_TEST_CONSOLE"):
        with open(os.environ["TZ_TEST_CONSOLE"], "wb") as f:
            f.write(out)
    os.remove(disk)
    os.rmdir(work)
print("FAILED" if failed else "PASS")
sys.exit(1 if failed else 0)
