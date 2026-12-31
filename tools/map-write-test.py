#!/usr/bin/env python3
"""QEMU test of writable shared mappings of files across the end of the machine (docs/kernel/memory-and-exec.md).

usage: tools/map-write-test.py <build directory>      (a TESTS=1 build of the kernel, c3os.elf in it)

A program writes into a mapped file and stays:
  - without msync(), then "reboot": the file holds it after the boot
  - without msync(), then "poweroff": the same, from a new QEMU
  - without msync(), then "kill" and at once "poweroff": the same
  - with msync(MS_SYNC), then the power is cut: the same
  - with no block left on the disk: msync() says so, and writes the pages once there is room
The disk is served by tools/lossydisk.py: what was not flushed when QEMU ends is dropped.

Exit status 0 only if every case passed. Uses no network port."""
import os, random, re, subprocess, sys, tempfile, threading, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from lossydisk import Disk

KERNEL = os.path.join(sys.argv[1] if len(sys.argv) > 1 else "build-arm64", "c3os.elf")
work = tempfile.mkdtemp(prefix="map-write-")
IMAGE, SOCK = os.path.join(work, "disk.img"), os.path.join(work, "disk.sock")
with open(IMAGE, "wb") as f:
    f.truncate(32 << 20)
failed = 0


class Machine:
    def __init__(self):
        self.disk = Disk(IMAGE, SOCK, random.Random(1))
        self.out = bytearray()
        self.qemu = subprocess.Popen(
            ["qemu-system-aarch64", "-M", "virt,gic-version=2", "-cpu", "cortex-a57",
             "-smp", os.environ.get("QEMU_SMP", "4"), "-m", "128M", "-kernel", KERNEL,
             "-global", "virtio-mmio.force-legacy=false",
             "-drive", f"file=nbd+unix:///?socket={SOCK},if=none,format=raw,id=hd0",
             "-device", "virtio-blk-device,drive=hd0", "-device", "virtio-rng-device",
             "-display", "none", "-serial", "stdio", "-monitor", "none"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        threading.Thread(target=self.read, daemon=True).start()

    def read(self):
        while data := self.qemu.stdout.read1(4096):
            self.out.extend(data)

    def wait(self, text, start=0, seconds=120):
        end = time.time() + seconds
        while time.time() < end:
            if text.encode() in self.out[start:]:
                return True
            time.sleep(0.05)
        return False

    def type(self, line):
        start = len(self.out)
        self.qemu.stdin.write((line + "\r").encode())
        self.qemu.stdin.flush()
        return start

    def run(self, line, expect="root@meoos:", seconds=120):
        start = self.type(line)
        self.wait(expect, start + len(line), seconds)
        return self.out[start:].decode(errors="replace")

    def login(self, start=0):
        ok = self.wait("login:", start, 60)
        self.type("root")
        return ok and self.wait("root@meoos:", start, 30)

    def end(self):
        """QEMU is gone (killed if it has not left): the disk keeps only what was flushed."""
        if self.qemu.poll() is None:
            self.qemu.kill()
        self.qemu.wait()
        return self.disk.power_cut(keep=0.0)


def check(name, ok, detail=""):
    global failed
    print(("ok   " if ok else "FAIL ") + name + ("" if ok else "\n     " + detail[-800:].replace("\n", "\n     ")))
    failed += not ok


def holds(machine, name):
    text = machine.run("maptest check")
    check(name, "maptest: 0 of" in text, text)


m = Machine()
try:
    check("boot", m.login(), m.out.decode(errors="replace"))
    text = m.run("maptest keep &", "maptest: kept")
    check("a program writes into a mapping and stays", "maptest: kept" in text, text)
    start = m.type("reboot")
    check("the machine comes back from reboot", m.login(start), m.out[start:].decode(errors="replace"))
    holds(m, "what was in memory only is in the file after a reboot")

    text = m.run("maptest keep &", "maptest: kept")
    check("written again", "maptest: kept" in text, text)
    m.type("poweroff")
    try:
        m.qemu.wait(90)
    except subprocess.TimeoutExpired:
        pass
    check("poweroff ends the machine", m.qemu.poll() is not None)
    m.end()
    m = Machine()
    check("boot again", m.login(), m.out.decode(errors="replace"))
    holds(m, "and after poweroff and a new start")

    text = m.run("maptest keep &", "maptest: kept by")
    pid = re.search(r"kept by (\d+)\.", text)
    check("written a third time", pid, text)
    m.type(f"kill {pid.group(1) if pid else 0}; poweroff")       # the program is still ending when the machine goes
    try:
        m.qemu.wait(90)
    except subprocess.TimeoutExpired:
        pass
    check("poweroff right after a kill ends the machine", m.qemu.poll() is not None)
    m.end()
    m = Machine()
    check("boot after it", m.login(), m.out.decode(errors="replace"))
    holds(m, "what the ending program had written is in the file")

    m.run("rm /root/mapkept; sync")
    text = m.run("maptest synced &", "maptest: synced")
    check("a program writes into a mapping and calls msync()", "maptest: synced" in text, text)
    m.end()                                             # the power goes: nothing unflushed survives
    m = Machine()
    check("boot after the power cut", m.login(), m.out.decode(errors="replace"))
    holds(m, "what msync() returned for survives a power cut")

    text = m.run("maptest full", "maptest: all passed", 300)
    check("a full disk under a mapping", "maptest: all passed" in text, text)
finally:
    m.end()
    for name in (IMAGE, SOCK):
        if os.path.exists(name):
            os.remove(name)
    os.rmdir(work)
print("map-write-test: all passed" if not failed else f"map-write-test: {failed} FAILED")
sys.exit(1 if failed else 0)
