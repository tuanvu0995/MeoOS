#!/usr/bin/env python3
"""Tests of the file system through the shell, on QEMU; independent of which file system is built in.

    tools/fs-test.py <build dir> [--hvf] [--large] [case ...]

Cases (all but "large" by default):
  blank    a blank disk is formatted at first boot and the file system survives reboots
  foreign  disks that are neither blank nor ours are left byte for byte as they were (SHA-256 of the image
           before and after a boot), the boot log says so, and the system still starts and lets root in
  vfs      exclusive create (also two tasks racing), rename without replace, mkdir with a mode, the name and
           path limits, file times, renaming a directory with a subtree
  large    (--large, slow, needs about 10 GB of disk space; use --hvf) a file of 4.4 GB written across the
           2 GB and 4 GB marks and read back with its SHA-256, reads that straddle both marks, a write
           4.1 GB past the start of an empty file, sequential 32 KB writes. Needs a file system without
           littlefs's 2 GB file limit.

--hvf: run QEMU with -accel hvf (Apple Silicon); the default is plain emulation.
Uses no network ports. Files go to <build dir>/fs-test/. Exit status 0 if every case passed."""
import hashlib, os, re, subprocess, sys, threading, time

argv = sys.argv[1:]
def opt(name, has_value=False):
    if name not in argv: return None
    i = argv.index(name)
    v = argv[i + 1] if has_value else True
    del argv[i:i + (2 if has_value else 1)]
    return v
HVF, LARGE = opt("--hvf"), opt("--large")
BUILD = argv[0] if argv else "build-arm64"
CASES = argv[1:] or (["blank", "foreign", "vfs"] + (["large"] if LARGE else []))
OUT = os.path.join(BUILD, "fs-test")
QEMU = os.environ.get("QEMU", "qemu-system-aarch64")
MACH = ["-M", "virt,gic-version=3", "-accel", "hvf", "-cpu", "host", "-m", "1G"] if HVF else ["-M", "virt,gic-version=2", "-cpu", "cortex-a57", "-m", "256M"]
SEED_LINE = b"0123456789abcdef" * 3 + b"0123456789abcde\n"            # 64 bytes
results = []


def case(name, what, ok, evidence=""):
    results.append((name, ok))
    print("%s  (%s) %s%s" % ("PASS" if ok else "FAIL", name, what, "".join("\n        | " + l for l in str(evidence).splitlines() if l.strip())), flush=True)


class Guest:
    def __init__(self, image, extra=()):
        self.buf = ""
        self.p = subprocess.Popen([QEMU, *MACH, *extra, "-kernel", os.path.join(BUILD, "c3os.elf"), "-device", "ramfb",
            "-global", "virtio-mmio.force-legacy=false", "-drive", "file=%s,if=none,format=raw,id=hd0" % image,
            "-device", "virtio-blk-device,drive=hd0", "-device", "virtio-rng-device", "-display", "none", "-serial", "stdio", "-monitor", "none"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        threading.Thread(target=self.read, daemon=True).start()

    def read(self):
        while True:
            b = self.p.stdout.read1(4096)
            if not b: break
            self.buf += b.decode(errors="replace").replace("\r", "")

    def expect(self, rx, start=0, timeout=120):
        end = time.time() + timeout
        while time.time() < end:
            m = re.search(rx, self.buf[start:])
            if m: return m
            if self.p.poll() is not None: return None
            time.sleep(0.01)
        return None

    def login(self, timeout=120, after=0):
        if not self.expect(r"login: ", after, timeout): return False
        time.sleep(1)                                           # boot messages still arrive on the console
        start = len(self.buf)
        self.p.stdin.write(b"root\r"); self.p.stdin.flush()
        return bool(self.expect(r"# $", start, 60))

    def run(self, line, timeout=120):
        """Run a shell line; returns its output, or None on timeout."""
        start = len(self.buf)
        self.p.stdin.write((line + "; echo END-$((40+2))\r").encode())
        self.p.stdin.flush()
        m = self.expect(r"\nEND-42\n", start, timeout)
        return self.buf[start:start + m.start()] if m else None

    def fs_lines(self):
        return "\n".join(re.findall(r"\[(?:fs|blk)\][^\n]*", self.buf))

    def stop(self):
        self.p.kill(); self.p.wait()


def sha(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""): h.update(b)
    return h.hexdigest()


def new_image(name, mb):
    path = os.path.join(OUT, name)
    with open(path, "wb") as f: f.truncate(mb << 20)
    return path


def test_blank():
    img = new_image("blank.img", 64)
    g = Guest(img)
    ok = g.login() and "blank disk, formatting" in g.buf and re.search(r"\[fs\] \w+ mounted on /", g.buf)
    out = g.run("echo kept > /root/k; cat /root/k; mount") if ok else ""
    ok = bool(ok and out is not None and "kept" in out)
    for _ in range(2):                                          # two reboots: mounted again, never formatted again
        if not ok: break
        start = len(g.buf)
        g.p.stdin.write(b"reboot\r"); g.p.stdin.flush()
        ok = bool(g.expect(r"\[fs\] \w+ mounted on /", start, 120)) and "formatting" not in g.buf[start:]
        ok = ok and g.login(after=start) and "kept" in (g.run("cat /root/k") or "")
    g.stop()
    case("blank", "a blank disk is formatted, and the file system and its files survive two reboots", ok, g.fs_lines())


def test_foreign():
    def one(name, what, fill):
        img = new_image(name + ".img", 64)
        with open(img, "r+b") as f: fill(f)
        before = sha(img)
        g = Guest(img)
        alive = g.login() and "alive" in (g.run("ls /proc > /dev/null; echo alive") or "")
        # the file system says the first, the updater (a disk that carries an A/B superblock) the second
        told = ("was NOT changed" in g.buf or "this disk is not used and not changed" in g.buf) and "mounted on /" not in g.buf
        g.stop()
        case(name, what + ": not mounted, not changed, system starts", bool(alive and told and sha(img) == before),
             g.fs_lines() + "\nimage SHA-256 before %s\nimage SHA-256 after  %s" % (before, sha(img)))
    def garbage(f): f.seek(0); f.write(os.urandom(1 << 20))
    def one_byte(f): f.seek((1 << 20) + 5); f.write(b"\x01")
    def tail(f): f.seek((64 << 20) - 100); f.write(b"backup table")
    def ab(f): f.seek(0); f.write(b"C3OSDSK2" + bytes(56))
    def lfs(f): f.seek(8); f.write(b"littlefs"); f.seek(4096 + 8); f.write(b"littlefs")
    one("foreign-garbage", "a disk that starts with 1 MB of random bytes", garbage)
    one("foreign-byte", "a disk with a single non-zero byte at 1 MB", one_byte)
    one("foreign-tail", "a disk with data only in its last sector", tail)
    one("foreign-ab", "a raw disk that carries an A/B superblock", ab)
    one("foreign-littlefs", "a disk with littlefs superblocks", lfs)


def test_vfs():
    """Exclusive create, rename without replace, mkdir with a mode, name and path limits, file times, directory rename.
    Most command lines here are short."""
    # a hardware clock that was never set, for the case about file times
    g = Guest(new_image("vfs.img", 64), ["-rtc", "base=1970-01-01"])
    ok = g.login()
    def sh(line, timeout=120):                                  # the output without the echo of the command line
        out = g.run(line, timeout) or ""
        return out.split("\n", 1)[1] if "\n" in out else ""
    sh("cd /root; echo one > one; echo two > two; mkdir race")
    out = sh("cp -n one two; cat two; cp -n one three; cat three")
    case("vfs-excl", "cp -n (exclusive create): an existing file is not replaced, a new one is made",
         ok and out.split() == ["cp:", "two:", "File", "exists", "two", "one"], out)
    # two tasks create the same 60 names exclusively at the same time: every name is made by exactly one of them
    # as two scripts: the shell runs no whole loop in the background (docs/system/shell.md)
    for name, source, mark in (("a", "one", "A"), ("b", "two", "B")):
        sh("echo 'i=0; while [ $i -lt 60 ]; do cp -n %s race/f$i && echo %s >> win%s; i=$((i+1)); done' > %s.sh" %
           (source, mark, mark, name))
    sh("sh a.sh > /dev/null 2>&1 & sh b.sh > /dev/null 2>&1", 300)
    time.sleep(4)
    out = sh("cat winA winB | wc -l; ls race | wc -l; cat race/f0 race/f59")
    nums = re.findall(r"^\s*(\d+)\s*$", out, re.M)
    case("vfs-excl-race", "two tasks racing on exclusive creates of the same 60 names: every name has exactly one winner",
         nums[:2] == ["60", "60"] and len(re.findall(r"^(one|two)$", out, re.M)) == 2, out + "\n(winners in total, files; then two of the files)")
    out = sh("mv -n one two; echo rc=$?; cat one two; mv -n one four; cat four; ls one")
    case("vfs-noreplace", "mv -n (rename without replace): refused onto an existing file, both files unchanged; done onto a new name",
         out.split()[:9] == ["mv:", "one:", "File", "exists", "rc=1", "one", "two", "one", "ls:"], out)
    out = sh("mkdir -m 700 private; stat private; mkdir plain; stat plain")
    case("vfs-mkdir-mode", "mkdir -m 700 makes a 0700 directory; plain mkdir still makes 0755", "(0700/" in out and "(0755/" in out, out)
    out = sh("echo x > %s; echo rc255=$?" % ("n" * 255)) + sh("echo x > %s; echo rc256=$?" % ("n" * 256))
    deep = "/root/" + "/".join(["d" * 200] * 4)                # 809 bytes
    sh("mkdir -p %s" % deep); sh("cd %s" % deep)
    out2 = sh("echo y > %s; echo rc1023=$?" % ("p" * (1023 - len(deep) - 1))) + sh("echo y > %s; echo rc1024=$?" % ("p" * (1024 - len(deep) - 1)))
    sh("cd /root")
    case("vfs-limits", "a name of 255 bytes and a path of 1023 work; 256 and 1024 are refused with 'File name too long'",
         "rc255=0" in out and "rc256=1" in out and "rc1023=0" in out2 and "rc1024=1" in out2 and (out + out2).count("too long") == 2, out + out2)
    fs = sh("mount")
    if "type littlefs" in fs:
        print("SKIP  (vfs-times) littlefs keeps no file times")
    else:
        out = sh("echo early > early; stat early")
        out2 = sh("date -u -s 2026-12-24 10:00:00; echo late > late; stat late; mkdir tdir; echo z > tdir/z; stat tdir")
        case("vfs-times", "a file written before the clock is set has no times; after `date -s` its times are that time, and a directory gets its mtime when an entry is added",
             out.count(": -") == 3 and out2.count("Modify: 2026-12-24 10:00:0") == 2 and "Access: 2026-12-24" in out2, out + out2)
    out = sh("mkdir -p tree/sub/deep; echo payload > tree/sub/deep/file; mv tree moved; cat moved/sub/deep/file; ls tree")
    case("vfs-dir-rename", "a directory with a subtree is renamed: the contents are under the new name only", "payload" in out and "No such file" in out, out)
    g.stop()


def test_large():
    img = new_image("large.img", 10240)
    chunk_doublings, chunks = 19, 141                           # 64 B << 19 = 32 MB (33.5 * 10^6); 141 chunks = 4.4 GB
    g = Guest(img)
    ok = g.login()
    def step(what, line, timeout):
        t = time.time(); out = g.run(line, timeout)
        print("        %s: %s (%.0f s)" % (what, "done" if out is not None else "TIMEOUT", time.time() - t), flush=True)
        return out
    g.run("echo %s > /root/c" % SEED_LINE.decode().strip())
    step("32 MB chunk", "i=0; while [ $i -lt %d ]; do cat /root/c /root/c > /root/t; mv /root/t /root/c; i=$((i+1)); done" % chunk_doublings, 1200)
    # 141 appends of 32 MB: an append of the 64th chunk ends exactly at 2 GB, so shift everything by 1 MB first
    step("1 MB head", "dd if=/root/c of=/root/big bs=1M count=1", 300)
    out = step("4.4 GB file", "i=0; while [ $i -lt %d ]; do cat /root/c >> /root/big; i=$((i+1)); done; ls -l /root/big" % (chunks - 1), 6 * 3600)
    chunk = SEED_LINE * (1 << chunk_doublings)
    size = (1 << 20) + (chunks - 1) * len(chunk)
    h = hashlib.sha256(); h.update(chunk[:1 << 20])
    for _ in range(chunks - 1): h.update(chunk)
    whole = step("SHA-256 of it", "sha256sum /root/big", 3 * 3600)
    case("large-write", "a %.2f GB file written by appending across 2 GB and 4 GB reads back with the right SHA-256" % (size / 2**30),
         bool(ok and out and str(size) in out and whole and h.hexdigest() in whole), (out or "")[-200:] + (whole or "")[-200:] + "\nexpected %s, %d bytes" % (h.hexdigest(), size))
    def region(mb):                                             # 2 MB read that starts 1 MB before the mark
        data = bytearray()
        start = (mb - 1) << 20
        for off in range(start, start + (2 << 20), 64): data += SEED_LINE          # the file is the 64-byte line repeated
        return hashlib.sha256(bytes(data)).hexdigest()
    for mark, mb in (("2 GB", 2048), ("4 GB", 4096)):
        out = step("read across " + mark, "dd if=/root/big of=/root/part bs=1M skip=%d count=2; sha256sum /root/part" % (mb - 1), 1200)
        case("large-read-" + mark[0] + "g", "a 2 MB read across the %s mark returns the right bytes" % mark, bool(out and region(mb) in out), (out or "")[-300:])
    g.run("rm /root/big /root/part", 1200)
    out = step("write at 4.1 GB", "dd if=/root/c of=/root/far bs=1M seek=4200 count=1; ls -l /root/far; dd if=/root/far of=/root/part bs=1M skip=4199 count=2; sha256sum /root/part", 6 * 3600)
    far = hashlib.sha256(bytes(1 << 20) + chunk[:1 << 20]).hexdigest()
    case("large-seek", "1 MB written at offset 4200 MB of a new file: the size is right, the gap reads as zeros, the data follows",
         bool(out and str((4201 << 20)) in out and far in out), (out or "")[-400:])
    g.run("rm /root/far /root/part", 1200)
    out = step("32 KB writes, 32 MB", "dd if=/root/c of=/root/seq bs=32K; sha256sum /root/seq", 3600)
    seq = hashlib.sha256(chunk).hexdigest()
    case("large-32k", "32 MB written in 32 KB pieces reads back right", bool(out and seq in out), (out or "")[-300:])
    g.stop()
    os.remove(img)


def main():
    os.makedirs(OUT, exist_ok=True)
    if "blank" in CASES: test_blank()
    if "foreign" in CASES: test_foreign()
    if "vfs" in CASES: test_vfs()
    if "large" in CASES: test_large()
    failed = [n for n, ok in results if not ok]
    print("== %d of %d cases passed%s" % (len(results) - len(failed), len(results), "; FAILED: " + " ".join(failed) if failed else ""))
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
