#!/usr/bin/env python3
"""Which of two disks does the system run from? On QEMU, with disk images made by this test only.

    tools/rootdisk-test.py <build dir>

The build dir needs c3os.elf, and for the loader cases c3boot.elf and ab-disk.img (make ... ab). Every case is
run with the disks in both orders on the QEMU command line. A disk that must not be used is compared byte for
byte (SHA-256) before and after. Files go to <build dir>/rootdisk-test/. Uses no network ports. Exit status 0 if
every case passed."""
import hashlib, os, re, subprocess, sys, threading, time

BUILD = sys.argv[1] if len(sys.argv) > 1 else "build-remote"
OUT = os.path.join(BUILD, "rootdisk-test")
QEMU = os.environ.get("QEMU", "qemu-system-aarch64")
MB = 1 << 20
results = []


def check(what, ok, evidence=""):
    results.append(ok)
    print("%s  %s%s" % ("PASS" if ok else "FAIL", what,
                        "" if ok else "".join("\n        | " + l for l in str(evidence).splitlines()[-25:])), flush=True)


class Guest:
    def __init__(self, kernel, disks, usb=None):
        self.buf = ""
        args = [QEMU, "-M", "virt,gic-version=2", "-cpu", "cortex-a57", "-m", "256M", "-kernel", os.path.join(BUILD, kernel),
                "-device", "ramfb", "-global", "virtio-mmio.force-legacy=false", "-device", "virtio-rng-device",
                "-display", "none", "-serial", "stdio", "-monitor", "none"]
        for i, image in enumerate(disks):
            args += ["-drive", "file=%s,if=none,format=raw,id=hd%d" % (image, i), "-device", "virtio-blk-device,drive=hd%d" % i]
        if usb:
            args += ["-drive", "file=%s,if=none,format=raw,id=usb0" % usb, "-device", "qemu-xhci",
                     "-device", "usb-storage,drive=usb0"]
        self.p = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        threading.Thread(target=self.read, daemon=True).start()

    def read(self):
        while True:
            b = self.p.stdout.read1(4096)
            if not b:
                break
            self.buf += b.decode(errors="replace").replace("\r", "")

    def expect(self, rx, start=0, timeout=180):
        end = time.time() + timeout
        while time.time() < end:
            m = re.search(rx, self.buf[start:])
            if m:
                return m
            if self.p.poll() is not None:
                return None
            time.sleep(0.05)
        return None

    def login(self):
        if not self.expect(r"login: "):
            return False
        time.sleep(1)                                   # boot messages still arrive on the console
        start = len(self.buf)
        self.p.stdin.write(b"root\r")
        self.p.stdin.flush()
        return bool(self.expect(r"# $", start, 60))

    def run(self, line):
        start = len(self.buf)
        self.p.stdin.write((line + "; echo END-$((40+2))\r").encode())
        self.p.stdin.flush()
        m = self.expect(r"\nEND-42\n", start, 60)
        return self.buf[start:start + m.start()] if m else ""

    def stop(self):
        self.p.kill()
        self.p.wait()


def sha(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while chunk := f.read(MB):
            h.update(chunk)
    return h.hexdigest()


def image(name, source=None, size=64 * MB, write=()):
    path = os.path.join(OUT, name)
    if source:                                          # a sparse copy: the images are mostly zeros
        with open(source, "rb") as src, open(path, "wb") as f:
            while chunk := src.read(MB):
                if chunk.count(0) == len(chunk):
                    f.seek(len(chunk), os.SEEK_CUR)
                else:
                    f.write(chunk)
            f.truncate()
    else:
        with open(path, "wb") as f:
            f.truncate(size)
    with open(path, "r+b") as f:
        for offset, data in write:
            f.seek(offset)
            f.write(data)
    return path


def with_marker(name, mark, source=None, kernel="c3os.elf"):
    """A system disk that has booted once and holds /root/mark."""
    path = image(name, source)
    g = Guest(kernel, [path])
    ok = g.login()
    g.run("echo %s > /root/mark; sync" % mark)
    g.stop()
    if not ok:
        sys.exit("cannot prepare %s:\n%s" % (name, g.buf[-3000:]))
    return path


def boots_from(what, kernel, system, other, mark):
    """Both orders: the system on 'system' comes up and 'other' stays as it was."""
    for order, name in ((0, "system disk first"), (1, "system disk second")):
        a, b = image("run-system.img", system), image("run-other.img", other)
        before = sha(b)
        g = Guest(kernel, [a, b] if order == 0 else [b, a])
        out = g.run("cat /root/mark") if g.login() else ""
        g.stop()
        check("%s, %s: boots from the system disk" % (what, name), mark in out if mark else "# " in g.buf, g.buf)
        check("%s, %s: the other disk is unchanged" % (what, name), sha(b) == before)


def refuses(what, kernel, one, two, said, usb=None):
    for order in (0, 1):
        a, b = image("run-one.img", one), image("run-two.img", two)
        files = [a, b] + ([image("run-usb.img", usb)] if usb else [])
        before = [sha(f) for f in files]
        g = Guest(kernel, [a, b] if order == 0 else [b, a], files[2] if usb else None)
        m = g.expect(said)
        time.sleep(3)
        g.stop()
        check("%s, order %d: refused and said so" % (what, order + 1), bool(m), g.buf)
        check("%s, order %d: every disk unchanged" % (what, order + 1), [sha(f) for f in files] == before)


def main():
    os.makedirs(OUT, exist_ok=True)
    plain = with_marker("plain.img", "PLAIN")
    plain2 = with_marker("plain2.img", "PLAIN2")
    blank = image("blank.img")
    gpt = image("gpt.img", write=[(510, b"\x55\xaa"), (512, b"EFI PART"), (MB, b"somebody's data")])
    foreign = image("foreign.img", write=[(1024, b"not ours"), (8 * MB, b"somebody's data")])
    boots_from("plain system and a blank disk", "c3os.elf", plain, blank, "PLAIN")
    boots_from("plain system and a partitioned disk", "c3os.elf", plain, gpt, "PLAIN")
    boots_from("plain system and a foreign disk", "c3os.elf", plain, foreign, "PLAIN")
    refuses("a blank disk and a partitioned disk", "c3os.elf", blank, gpt, r"CANNOT TELL")
    refuses("two blank disks", "c3os.elf", blank, image("blank2.img"), r"CANNOT TELL")
    refuses("two file systems and a blank USB disk", "c3os.elf", plain, plain2, r"CANNOT TELL", usb=blank)
    refuses("two disks with a file system", "c3os.elf", plain, plain2, r"CANNOT TELL")

    ab_source = os.path.join(BUILD, "ab-disk.img")
    if not os.path.exists(os.path.join(BUILD, "c3boot.elf")) or not os.path.exists(ab_source):
        check("loader cases: c3boot.elf and ab-disk.img are there", False)
    else:
        ab = with_marker("ab.img", "AB", ab_source, "c3boot.elf")
        boots_from("loader: A/B system and a disk with a file system", "c3boot.elf", ab, plain, "AB")
        boots_from("loader: A/B system and a blank disk", "c3boot.elf", ab, blank, "AB")
        boots_from("loader: A/B system and a partitioned disk", "c3boot.elf", ab, gpt, "AB")
        boots_from("direct: A/B system and a blank disk", "c3os.elf", ab, blank, "AB")
        refuses("loader: two A/B disks", "c3boot.elf", ab, image("ab2.img", ab), r"more than one disk holds")
        refuses("loader: two disks and no A/B", "c3boot.elf", plain, blank, r"none of the disks holds")
        refuses("direct: A/B disk and another file system", "c3os.elf", ab, plain, r"CANNOT TELL")

    print("rootdisk: %d checks, %d failed" % (len(results), results.count(False)))
    sys.exit(0 if results and all(results) else 1)


main()
