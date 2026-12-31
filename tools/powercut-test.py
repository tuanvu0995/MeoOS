#!/usr/bin/env python3
"""Power-cut test of the file system on QEMU: a disk that loses unflushed writes.

    tools/powercut-test.py [build dir] [rounds] [seed]     (default: build-arm64 20 1)

The disk is served to QEMU by tools/lossydisk.py, which behaves like a drive with a volatile write cache:
a write is kept in memory until the guest sends a flush. Each round boots MeoOS, runs a file workload and
kills QEMU at a random moment at which writes are waiting in that cache; about half of the unflushed
writes are then thrown away. The next boot must mount the file system without formatting it, and every
file whose creation had finished (the guest printed its marker after sync returned) must be there with
the right contents; the file being written at the cut may be missing, empty or complete, nothing else.

DISK_MB=64 in the environment makes the disk run full after about fifteen rounds, so that the cuts also
hit operations that fail for lack of space.

Not covered: torn writes (half of one request) and a host that loses flushed data.
Uses no network ports (unix sockets below the build directory). Exit status 0 if every round passed."""
import hashlib, os, random, re, subprocess, sys, threading, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from lossydisk import Disk

args = sys.argv[1:]
BUILD = args[0] if len(args) > 0 else "build-arm64"
ROUNDS = int(args[1]) if len(args) > 1 else 20
rng = random.Random(int(args[2]) if len(args) > 2 else 1)
QEMU = os.environ.get("QEMU", "qemu-system-aarch64")
# ACCEL=hvf in the environment: run on the host CPU (Apple Silicon), several times faster; the default emulates
MACH = ["-M", "virt,gic-version=3", "-accel", "hvf", "-cpu", "host"] if os.environ.get("ACCEL") == "hvf" else ["-M", "virt,gic-version=2", "-cpu", "cortex-a57"]
OUT = os.path.join(BUILD, "powercut-test")
IMAGE, SOCK = os.path.join(OUT, "disk.img"), os.path.join(OUT, "nbd.sock")
DISK_MB = int(os.environ.get("DISK_MB", 256))                 # 256: room for what the cuts leave behind; 64: the disk runs full
SEED_HEX = "0123456789abcdef" * 3 + "0123456789abcde"       # 63 characters + newline = 64 bytes
SEED_DOUBLINGS = 10                                         # 64 KB
SEED = (SEED_HEX + "\n").encode() * (1 << SEED_DOUBLINGS)


def new_disk():
    return Disk(IMAGE, SOCK, rng)


class Guest:
    def __init__(self):
        self.buf = ""
        self.p = subprocess.Popen([QEMU, *MACH, "-smp", os.environ.get("QEMU_SMP", "2"), "-m", "128M",
            "-kernel", os.path.join(BUILD, "c3os.elf"), "-device", "ramfb", "-global", "virtio-mmio.force-legacy=false",
            "-drive", "file=nbd+unix:///?socket=%s,if=none,format=raw,id=hd0" % SOCK, "-device", "virtio-blk-device,drive=hd0",
            "-device", "virtio-rng-device", "-display", "none", "-serial", "stdio", "-monitor", "none"]
            + os.environ.get("QEMU_EXTRA", "").split(),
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
            time.sleep(0.01)
        return None

    def run(self, line, timeout=120):
        """Run a shell line; returns its output, or None on timeout."""
        start = len(self.buf)
        self.p.stdin.write((line + "; echo END-$?\r").encode())
        self.p.stdin.flush()
        m = self.expect(r"\nEND-\d+\n", start, timeout)
        return self.buf[start:start + m.start()] if m else None

    def kill(self):
        self.p.kill()
        self.p.wait()


def boot(first):
    disk, g = new_disk(), Guest()
    if not g.expect(r"login: ", 0, 90): return disk, g, "no login prompt"
    if not first and re.search(r"formatting|no filesystem", g.buf): return disk, g, "the file system was formatted again"
    if not re.search(r"\[fs\] \w+ mounted on /", g.buf): return disk, g, "not mounted:\n" + "\n".join(re.findall(r"\[fs\][^\n]*", g.buf))
    g.p.stdin.write(b"root\r"); g.p.stdin.flush()
    if not g.expect(r"\n\S+# ", 0, 30): return disk, g, "no shell"      # boot messages may still follow the prompt
    time.sleep(0.5)
    return disk, g, None


def check(g, rnd, done):
    """Files 0..done-1 of round rnd must be complete. File 'done', being written at the cut, may be missing or
    hold a prefix of the data, nothing else."""
    want = hashlib.sha256(SEED).hexdigest()
    for i in range(done + 1):
        out = g.run("cat /root/r%d/a%d; wc -c /root/r%d/b%d; sha256sum /root/r%d/b%d" % (rnd, i, rnd, i, rnd, i))
        if out is None: return "check of file %d timed out" % i
        small, big = "payload-%d-%d" % (rnd, i) in out, want in out
        if i < done and not (small and big): return "file %d of round %d is damaged or missing:\n%s" % (i, rnd, out[-400:])
        if i == done and not big and "No such file" not in out.split("wc -c")[-1]:
            m, h = re.search(r"\n\s*(\d+) /root/r%d/b%d" % (rnd, i), out), re.search(r"\n([0-9a-f]{64}) ", out)
            if not m or not h or int(m.group(1)) > len(SEED) or hashlib.sha256(SEED[:int(m.group(1))]).hexdigest() != h.group(1):
                return "the file written at the cut has wrong contents:\n%s" % out[-400:]
    return None


def main():
    os.makedirs(OUT, exist_ok=True)
    with open(IMAGE, "wb") as f: f.truncate(DISK_MB << 20)
    disk, g, err = boot(True)
    if not err:
        g.run("echo %s > /root/seed" % SEED_HEX)
        out = g.run("i=0; while [ $i -lt %d ]; do cat /root/seed /root/seed > /root/t; mv /root/t /root/seed; i=$((i+1)); done; sync; sha256sum /root/seed" % SEED_DOUBLINGS, 300)
        if not out or hashlib.sha256(SEED).hexdigest() not in out: err = "could not create the seed file"
    failed, prev = 0, None                                  # prev: (round, files finished before the cut)
    for rnd in range(ROUNDS):
        if err: break
        g.run("mkdir /root/r%d" % rnd)
        start = len(g.buf)
        old = "rm /root/r%d/a$i /root/r%d/b$i; " % (prev[0], prev[0]) if prev else ""
        # the marker is only printed if both files were written (a full disk must not look like success)
        g.p.stdin.write(("i=0; while [ $i -lt 200 ]; do echo payload-%d-$i > /root/r%d/a$i && cp /root/seed /root/r%d/b$i && sync && "
                         "echo DONE-$i; %si=$((i+1)); done\r" % (rnd, rnd, rnd, old)).encode())
        g.p.stdin.flush()
        time.sleep(rng.uniform(0.2, 4.0))
        disk.arm(rng.randint(1, 16))                        # cut in the middle of a file, with writes not yet flushed
        disk.cut.wait(10)
        g.kill()
        unflushed, lost, flushes = disk.power_cut(), disk.dropped, disk.flushes - 1
        marks = re.findall(r"\nDONE-(\d+)\n", g.buf[start:])
        done = int(marks[-1]) + 1 if marks else 0
        disk, g, err = boot(False)
        if not err: err = check(g, rnd, done)
        if not err and "No such file" in (g.run("sha256sum /root/seed") or "No such file"): err = "the seed file is gone"
        print("%s  round %2d: cut after %3d files, %3d unflushed writes of which %3d lost, %d flushes%s"
              % ("FAIL" if err else "PASS", rnd, done, unflushed, lost, flushes, "" if not err else "\n      " + err), flush=True)
        if err:
            failed += 1
            with open(os.path.join(OUT, "round%d.log" % rnd), "w") as f: f.write(g.buf)
            err = None if "damaged" in err or "wrong contents" in err else err      # these leave a running guest: go on
        prev = (rnd, done)
    g.kill()
    if err: print("FAIL  " + err); failed += 1
    print("== %d of %d rounds passed" % (ROUNDS - failed, ROUNDS))
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
