#!/usr/bin/env python3
"""A/B update tests on QEMU: signed updates, rejection of bad images, rollback, power cuts.

    tools/update-test.py [build dir]          (default: build-arm64)

Builds three systems (version 0.1.0, 0.2.0 and a 0.3.0 that faults during boot), makes good and
bad update images from them, and drives MeoOS over the serial console of a headless QEMU. Each case
prints PASS or FAIL with the console lines that decided it; the full console logs are kept in
<build dir>/update-test/.

Exit status: 0 only if every case ran and passed; 1 if a case failed; 2 if the run could not be set
up or was cut short (build, QEMU missing, first boot, copying the update files), with a line
"SETUP FAILED: <step>" that names the step. A later case is never run on a broken setup.

JOBS=<n> sets the number of parallel build jobs (default 8; use 2 on a busy computer).
QEMU_SMP in the environment sets the number of cores (default 2).

Needs qemu-system-aarch64, the cross compiler and python3. Uses no network ports: the console is a
pipe and update files reach the guest through QEMU's fw_cfg ("update fetch"). The disk image and
every other file it writes are below <build dir>. See docs/system/updates.md."""
import atexit, glob, hashlib, os, re, shutil, struct, subprocess, sys, threading, time, zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = sys.argv[1] if len(sys.argv) > 1 else "build-arm64"
OUT = os.path.join(BUILD, "update-test")
C3UPDATE = [sys.executable, os.path.join("tools", "c3update.py")]
TEST_KEY = os.path.join(".test-keys", "update-test-key")
QEMU = os.environ.get("QEMU", "qemu-system-aarch64")
QEMU_SMP = os.environ.get("QEMU_SMP", "2")      # cores of the virtual machine, as in soc/qemu-virt/soc.mk
sys.path.insert(0, os.path.join(ROOT, "tools"))

# the versions of the builds, oldest first
V1, V2, V3 = "0.1.0", "0.2.0", "0.3.0"

results = []
running = []        # QEMU processes that are still up; none may outlive the script

def log(msg):
    print(msg, flush=True)

def abort(step, evidence=()):
    """The run cannot go on: say which step failed and end with exit status 2."""
    for l in evidence:
        log("        | " + l)
    log("\nSETUP FAILED: %s" % step)
    log("== %d cases ran before that; console logs: %s" % (len(results), OUT))
    sys.exit(2)

@atexit.register
def stop_qemu():
    for p in running:
        if p.poll() is None:
            p.kill()

def run(cmd, **kw):
    try:
        r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, **kw)
    except OSError as e:
        abort("cannot run %s: %s" % (cmd[0], e))
    if r.returncode:
        abort("command failed with status %d: %s" % (r.returncode, " ".join(cmd)), r.stdout[-3000:].split("\n"))
    return r.stdout

def make(build, *args):
    run(["make", "BUILD=" + build, "-j" + os.environ.get("JOBS", "8")] + list(args))    # JOBS=2 on a busy machine

def variant(suffix, *args, objects=("kernel/update.c.o",)):
    """A second build that differs only in some flags: copy the objects, rebuild what changes (the
    object files that the flags are for, and everything linked from them)."""
    build = BUILD + suffix
    if not os.path.isdir(build):
        shutil.copytree(BUILD, build, ignore=shutil.ignore_patterns("update-test", "update-gui", "update-powercut", "*.img", "._*"))
    for f in tuple(objects) + ("c3os.elf", "c3os.bin", "system.upd"):
        try: os.remove(os.path.join(build, f))
        except FileNotFoundError: pass
    if any(a.startswith("VERSION=") for a in args):
        # the copied .d files still name the first build's version header, so make would not see the change
        for dep in glob.glob(os.path.join(build, "**", "*.d"), recursive=True):
            if "gen/c3version.h" in open(dep).read():
                try: os.remove(dep[:-2] + ".o")
                except FileNotFoundError: pass
    make(build, os.path.join(build, "system.upd"), *args)
    return os.path.join(build, "system.upd")

class Qemu:
    """One QEMU process ("power on" until kill() = "power cut") on a disk image."""
    def __init__(self, disk, name, files=(), kernel=None, extra=(), cache="writethrough"):
        # cache: QEMU's cache mode for the disk. "writethrough" makes every write durable on the host
        # at once; a test that needs the guest's flushes to matter (lossydisk.py) passes "writeback".
        self.buf = ""
        self.pos = 0
        self.logf = open(os.path.join(OUT, name + ".log"), "w")
        args = [QEMU, "-M", "virt,gic-version=2", "-cpu", "cortex-a57", "-smp", QEMU_SMP, "-m", "128M",
                "-kernel", kernel or os.path.join(BUILD, "c3boot.elf"),
                "-device", "ramfb", "-device", "virtio-keyboard-device", "-device", "virtio-tablet-device",
                "-global", "virtio-mmio.force-legacy=false",
                "-drive", "file=%s,if=none,format=raw,id=hd0,cache=%s" % (disk, cache),
                "-device", "virtio-blk-device,drive=hd0",
                "-display", "none", "-serial", "stdio", "-monitor", "none"]
        for n, path in files:
            args += ["-fw_cfg", "name=opt/c3os/%s,file=%s" % (n, path)]
        args += list(extra)
        try:
            self.p = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        except OSError as e:
            abort("cannot start QEMU (%s): %s" % (QEMU, e))
        running.append(self.p)
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        while True:
            b = self.p.stdout.read1(4096)
            if not b:
                break
            t = b.decode(errors="replace").replace("\r", "")
            self.buf += t
            self.logf.write(t); self.logf.flush()

    def expect(self, pattern, timeout=60):
        """Wait for a regex in the output after the last match. Returns the match, or None on timeout."""
        end = time.time() + timeout
        while True:
            m = re.search(pattern, self.buf[self.pos:])
            if m:
                self.pos += m.end()
                return m
            if time.time() > end or self.p.poll() is not None:
                return None
            time.sleep(0.05)

    def send(self, line):
        self.p.stdin.write(line.encode() + b"\r"); self.p.stdin.flush()

    def login(self, timeout=60):    # timeout: for the login prompt
        if not self.expect(r"login: ", timeout):
            return False
        time.sleep(0.5)
        self.send("root")
        return self.expect(r"root@meoos:[^#]*# ", 20) is not None

    def cmd(self, line, timeout=60):
        """Run a shell command; returns (exit status, its output)."""
        start = len(self.buf)
        self.pos = start
        self.send(line + "; echo __rc=$?")
        m = self.expect(r"__rc=(-?\d+)", timeout)
        text = self.buf[start:]
        return (int(m.group(1)) if m else None), text

    def kill(self):
        if self.p.poll() is None:
            self.p.kill()
            self.p.wait()
        time.sleep(0.2)
        self.logf.close()

def lines(text, *needles):
    """The console lines that contain one of the needles (for the report)."""
    seen = []
    for l in text.split("\n"):
        l = l.strip()
        if l and any(n in l for n in needles) and "__rc" not in l and l not in seen:
            seen.append(l)
    return seen

def case(tag, title, ok, evidence):
    results.append((tag, title, ok))
    log("%s  (%s) %s" % ("PASS" if ok else "FAIL", tag, title))
    for l in evidence:
        log("        | " + l)

def state_of(disk):
    return run(C3UPDATE + ["info", disk])

def patch(disk, offset, data):
    with open(disk, "r+b") as f:
        f.seek(offset); f.write(data)

def main():
    os.chdir(ROOT)
    os.makedirs(OUT, exist_ok=True)
    log("== building: version %s (%s), version %s, version %s that cannot boot" % (V1, BUILD, V2, V3))
    make(BUILD, "ab", "VERSION=" + V1)
    v1 = os.path.join(BUILD, "system.upd")
    v2 = variant("-v2", "VERSION=" + V2)
    v3bad = variant("-bootfail", "VERSION=" + V3, "UPDATE_DEFS=-DUPDATE_TEST_BOOTFAIL")
    # a system that boots, but whose console service never stays up while other tasks carry its names;
    # its trial period is shortened so that the three tries do not take five minutes
    v3fake = variant("-fakeconsole", "VERSION=" + V3, "UPDATE_DEFS=-DUPDATE_TEST_FAKECONSOLE -DUPDATE_CONFIRM_TIMEOUT_MS=15000")

    sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'sdk', 'tools'))   # the SDK's tools
    import c3update, c3sign, c3version
    seed = c3update.load_seed(TEST_KEY)
    good = open(v2, "rb").read()
    def write(name, data):
        path = os.path.join(OUT, name)
        open(path, "wb").write(data)
        return path
    # signed by a key the device does not trust
    payload2 = good[c3update.HDR_SIZE:]
    badsig = write("badsig.upd", c3update.build_image(os.urandom(32), payload2, c3version.number(V2), "MeoOS-" + V2))
    # one payload byte flipped after signing; a header field changed after signing; cut off; not even a header
    corrupt = bytearray(good); corrupt[c3update.HDR_SIZE + len(payload2) // 2] ^= 0x01
    corrupt = write("corrupt.upd", bytes(corrupt))
    hdrmod = bytearray(good); hdrmod[16] = 9         # a byte of the version field
    hdrmod = write("hdrmod.upd", bytes(hdrmod))
    trunc = write("truncated.upd", good[:len(good) * 6 // 10])
    tiny = write("tiny.upd", good[:1000])
    # correctly signed, but the payload is not a system at all: verifies, then hangs when started
    garbage = write("garbage.upd", c3update.build_image(seed, os.urandom(300000), c3version.number("0.4.0"), "garbage-0.4.0"))
    # the running 0.2.0 again, as if built earlier and later: only the build number in the name differs
    earlier = write("earlier.upd", c3update.build_image(seed, payload2, c3version.number(V2), "meoos-%s+200001010000" % V2))
    later = write("later.upd", c3update.build_image(seed, payload2, c3version.number(V2), "meoos-%s+999912312359" % V2))
    files = [("earlier", earlier), ("later", later), ("good", v2), ("badsig", badsig), ("corrupt", corrupt), ("hdrmod", hdrmod), ("truncated", trunc),
             ("tiny", tiny), ("bootfail", v3bad), ("fakeconsole", v3fake), ("garbage", garbage), ("old", v1)]

    disk = os.path.join(OUT, "disk.img")
    run(C3UPDATE + ["disk", "-o", disk, "--size-mb", "512", v1])
    marker = "keep-me-%s" % hashlib.sha256(os.urandom(8)).hexdigest()[:12]

    # ---------------- boot 1: version 0.1.0 in slot A ----------------
    log("== boot 1: fresh disk, version 0.1.0 in slot A")
    q = Qemu(disk, "boot1", files)
    boot = q.expect(r"\[update\] running system slot (\w), version ([\d.]+)", 60)
    if not boot or not q.login():
        what = "QEMU exited with status %d" % q.p.returncode if q.p.poll() is not None else "no login within the time limit"
        abort("version 0.1.0 does not boot from slot A through the loader (%s)" % what, lines(q.buf, "[loader]", "[update]", "qemu")[-8:])
    case("setup", "version 0.1.0 boots from slot A through the loader", boot.group(1) == "A" and boot.group(2) == "0.1.0",
         lines(q.buf, "[loader] slot", "[loader] booting", "[update] running", "TEST signing key"))
    q.cmd("mkdir -p /var/upd")
    q.cmd("echo %s > /root/marker.txt" % marker)
    for n, _ in files:
        rc, out = q.cmd("update fetch %s /var/upd/%s.upd" % (n, n), 120)
        if rc != 0:
            what = "no answer within 120 s" if rc is None else "update fetch returned %d" % rc
            abort("copy %s to the data partition (%s)" % (n, what), lines(out, "update:", "fetch"))
    _, shas = q.cmd("sha256sum /var/upd/good.upd")
    same = hashlib.sha256(good).hexdigest() in shas
    case("setup", "update files copied to the data partition (hash of good.upd matches the host's)", same, lines(shas, "good.upd")[-1:])

    # (b) bad signature
    rc, out = q.cmd("update apply /var/upd/badsig.upd")
    _, st = q.cmd("update status")
    case("b", "image signed with an untrusted key is rejected, still on A, nothing pending",
         rc != 0 and "bad signature" in out and "pending -" in st and "slot A, version 0.1.0" in st,
         lines(out, "update:") + lines(st, "system:", "boot state:", "slot B"))
    rc, out = q.cmd("update apply /var/upd/hdrmod.upd")
    case("b2", "header changed after signing is rejected", rc != 0 and "bad signature" in out, lines(out, "update:"))

    # (c) corrupted / truncated
    rc, out = q.cmd("update apply /var/upd/corrupt.upd")
    case("c1", "image with a flipped payload byte is rejected", rc != 0 and "hash mismatch" in out, lines(out, "update:"))
    rc, out = q.cmd("update apply /var/upd/truncated.upd")
    case("c2", "truncated image is rejected", rc != 0 and "truncated image" in out, lines(out, "update:"))
    rc, out = q.cmd("update apply /var/upd/tiny.upd")
    case("c3", "file shorter than a header is rejected", rc != 0 and "truncated image" in out, lines(out, "update:"))
    _, st = q.cmd("update status")
    case("c4", "after the rejected images: still slot A, nothing pending, slot B untouched",
         "pending -" in st and "slot A, version 0.1.0" in st and re.search(r"slot B: empty\s+no valid image", st) is not None,
         lines(st, "system:", "boot state:", "slot B"))

    # (f) runtime writes to the system area
    rc, out = q.cmd("update wptest")
    rc2, ver = q.cmd("update verify", 120)
    rows = len(re.findall(r"-> [^\n]*\brefused\b", out))
    case("f", "runtime writes to the system partitions are refused by the block driver (13 ways); slot A still verifies",
         rc == 0 and "all writes refused" in out and "BUG" not in out and rows == 13 and "slot A: ok" in ver
         and re.search(r"updater path -> end of the data partition\s+refused", out) is not None
         and re.search(r"read of the disk's last block, at \d+ MB: ok", out) is not None,
         lines(out, "refused", "WRITTEN", "last block", "wptest:")[-16:] + lines(ver, "slot A"))

    # (e) power cut in the middle of writing the update
    q.pos = len(q.buf)
    q.send("update apply /var/upd/good.upd --slow 400")
    hit = q.expect(r"writing slot B: [3-6]\d%", 120)
    q.kill()                                    # SIGKILL: QEMU gets no chance to finish anything
    cut = lines(q.buf, "update: writing slot")[-1:]
    log("== boot 2: after the power cut")
    q = Qemu(disk, "boot2", files)
    boot = q.expect(r"\[update\] running system slot (\w), version ([\d.]+)[^\n]*", 60)
    ok = bool(hit and boot and boot.group(1) == "A" and "ON TRIAL" not in boot.group(0) and q.login())
    _, st = q.cmd("update status") if ok else (None, "")
    _, mk = q.cmd("cat /root/marker.txt") if ok else (None, "")
    case("e", "QEMU killed while slot B was being written: next boot is slot A, B not bootable, data intact",
         ok and "pending -" in st and re.search(r"slot B: writing\s+no valid image", st) is not None and marker in mk
         and "last update: Installing version 0.2.0 failed: interrupted by a restart or power loss." in st,
         cut + lines(q.buf, "[loader] state", "[loader] booting", "[update] running") + lines(st, "boot state:", "slot B", "last update:") + lines(mk, marker))

    # (e2) the machine is restarted from the shell in the middle of an installation: the old system
    # comes back, the slot is not bootable, and the last result says that the installation was interrupted
    q.pos = len(q.buf)
    q.send("update apply /var/upd/good.upd --slow 400 &")
    hit = q.expect(r"writing slot B: [2-6]\d%", 120)
    q.send("reboot")
    boot = q.expect(r"\[update\] running system slot (\w), version ([\d.]+)[^\n]*", 120)
    ok = bool(hit and boot and boot.group(1) == "A" and "ON TRIAL" not in boot.group(0) and q.login())
    _, st = q.cmd("update status") if ok else (None, "")
    _, mk = q.cmd("cat /root/marker.txt") if ok else (None, "")
    case("e2", "restart from the shell while slot B was being written: slot A boots, B not bootable, the result says interrupted, data intact",
         ok and "pending -" in st and re.search(r"slot B: writing\s+no valid image", st) is not None and marker in mk
         and re.search(r"last update: Installing version 0.2.0 failed: interrupted by (shutdown|a restart or power loss)\.", st) is not None,
         lines(q.buf, "[loader] state", "[loader] booting", "[update] running")[-3:] + lines(st, "boot state:", "slot B", "last update:") + lines(mk, marker))
    if not ok:
        abort("no login after the restart during an installation; the remaining cases need it")

    # (a) good update A -> B
    q.pos = len(q.buf)
    q.send("settings set ui.accent 4; update apply /var/upd/good.upd -r")    # the setting: see case (a-set)
    trying = q.expect(r"\[loader\] trying pending slot B[^\n]*", 180)
    boot = q.expect(r"\[update\] running system slot (\w), version ([\d.]+)[^\n]*", 60)
    after_boot = q.pos
    conf = q.expect(r"\[update\] slot B \(version 0.2.0\) confirmed healthy[^\n]*", 60)
    ok = bool(trying and boot and boot.group(1) == "B" and "ON TRIAL" in boot.group(0) and conf)
    q.pos = after_boot                          # the login prompt is printed before the confirmation
    logged = ok and q.login()
    _, st = q.cmd("update status") if logged else (None, "")
    _, mk = q.cmd("cat /root/marker.txt") if logged else (None, "")
    case("a", "good update: boots slot B on trial, confirmed healthy, B becomes active, data partition untouched",
         bool(logged) and "active B" in st and "pending -" in st and "slot B, version 0.2.0" in st and marker in mk,
         lines(q.buf, "update: image verified", "update: slot B verified", "[update] version 0.2.0 installed", "[loader] trying pending",
               "[loader] slot B", "[update] running system slot B", "confirmed healthy") + lines(st, "system:", "boot state:") + lines(mk, marker))
    # the restart of "update apply -r" goes through system_shutdown(), which must write a setting changed in
    # the same command line before the reset
    _, acc = q.cmd("settings get ui.accent") if logged else (None, "")
    case("a-set", "a setting changed right before 'update apply -r' is still there after the restart",
         bool(logged) and re.search(r"^4\s*$", acc, re.M) is not None, lines(acc, "4"))
    q.kill()

    # the confirmation must survive a power cycle
    log("== boot 3: power cycle on the confirmed slot B")
    q = Qemu(disk, "boot3", files)
    boot = q.expect(r"\[update\] running system slot (\w), version ([\d.]+)[^\n]*", 60)
    ok = bool(boot and boot.group(1) == "B" and "ON TRIAL" not in boot.group(0) and q.login())
    case("a2", "after a power cycle the system is still slot B, not on trial", ok,
         lines(q.buf, "[loader] state", "[loader] booting", "[update] running"))
    if not ok:
        abort("the confirmed slot B does not boot after a power cycle; the remaining cases need it")

    # (g) downgrade
    rc, out = q.cmd("update apply /var/upd/old.upd")
    rc2, out2 = q.cmd("update apply /var/upd/old.upd --allow-downgrade")
    _, st = q.cmd("update status")
    case("g", "older version is rejected (also with --allow-downgrade, which needs a dev build)",
         rc != 0 and "downgrade refused" in out and rc2 != 0 and "UPDATE_DEV" in out2 and "pending -" in st,
         lines(out + out2, "update:") + lines(st, "boot state:"))

    # (g2) one version, two builds: the build number orders them
    rc, out = q.cmd("update apply /var/upd/earlier.upd")
    _, chk = q.cmd("update check")
    case("g2", "same version: an earlier build is refused as older, a later build is listed as newer",
         rc != 0 and "downgrade refused" in out
         and re.search(r"earlier\.upd: [^\n]*, older", chk) is not None
         and re.search(r"later\.upd: [^\n]*, newer", chk) is not None
         and re.search(r"good\.upd: [^\n]*, running", chk) is not None,
         lines(out, "update:") + lines(chk, "running:", "earlier.upd", "later.upd", "good.upd"))

    # (d) an update that verifies but cannot boot: kernel fault during boot, every time
    q.pos = len(q.buf)
    q.send("update apply /var/upd/bootfail.upd -r")
    tries = []
    for i in range(3):
        m = q.expect(r"\[loader\] trying pending slot A[^\n]*", 120)
        f = q.expect(r"TEST BUILD: deliberate kernel fault during boot", 60)
        tries.append(bool(m and f))
    rb = q.expect(r"\[loader\] ROLLBACK: pending slot A was never confirmed, returning to slot B", 120)
    boot = q.expect(r"\[update\] running system slot (\w), version ([\d.]+)[^\n]*", 60)
    ok = all(tries) and bool(rb and boot and boot.group(1) == "B" and boot.group(2) == "0.2.0")
    logged = ok and q.login()
    _, st = q.cmd("update status") if logged else (None, "")
    _, mk = q.cmd("cat /root/marker.txt") if logged else (None, "")
    case("d", "update whose system faults during boot: 3 tries, then automatic rollback to slot B, data intact",
         bool(logged) and "active B" in st and "pending -" in st and "rolled back" in st and marker in mk,
         lines(q.buf[-12000:], "[loader] trying pending", "deliberate kernel fault", "ROLLBACK", "[update] running system slot B", "[update] loader:")
         + lines(st, "system:", "boot state:", "slot A", "last loader result") + lines(mk, marker))
    if not logged:
        abort("no login after the rollback; the remaining cases need it")

    # (d3) an update that boots, but is not healthy: its console service is ended again and again,
    # while tasks named "console", "getty" and "sh" (and init, and the display server) are running.
    # Names must not count: it is never confirmed, and after three tries the old system is back.
    q.pos = start = len(q.buf)
    q.send("update apply /var/upd/fakeconsole.upd -r")
    tries = []
    for i in range(3):
        m = q.expect(r"\[loader\] trying pending slot A[^\n]*", 180)
        f = q.expect(r"TEST BUILD: tasks named console, getty and sh", 90)
        t = q.expect(r"\[update\] trial slot A did not become healthy in 15 s: restarting", 90)
        tries.append(bool(m and f and t))
    rb = q.expect(r"\[loader\] ROLLBACK: pending slot A was never confirmed, returning to slot B", 120)
    boot = q.expect(r"\[update\] running system slot (\w), version ([\d.]+)[^\n]*", 60)
    confirmed = "(version 0.3.0) confirmed healthy" in q.buf[start:]
    ok = all(tries) and not confirmed and bool(rb and boot and boot.group(1) == "B" and boot.group(2) == "0.2.0")
    logged = ok and q.login()
    _, st = q.cmd("update status") if logged else (None, "")
    case("d3", "update whose console service never stays up while other tasks carry its names: never confirmed, 3 tries, rollback",
         bool(logged) and "active B" in st and "pending -" in st and "rolled back" in st,
         ["tries that ended as not healthy: %s; confirmed: %s" % (tries, confirmed)]
         + lines(q.buf[start:], "TEST BUILD: tasks named", "did not become healthy", "ROLLBACK", "confirmed healthy")[-6:]
         + lines(st, "system:", "boot state:", "last loader result"))
    if not logged:
        abort("no login after the rollback of the unhealthy update; the remaining cases need it")

    # (d2) an update that verifies but hangs: nothing reboots it, so the "user" power-cycles
    rc, out = q.cmd("update apply /var/upd/garbage.upd", 180)
    q.kill()
    hangs = []
    for i in range(3):
        q = Qemu(disk, "boot-hang%d" % (i + 1), files)
        m = q.expect(r"\[loader\] booting slot A \(trial\)", 60)
        alive = q.expect(r"MeoOS \d", 6)                  # a kernel banner would mean it did boot
        hangs.append(bool(m) and alive is None)
        q.kill()
    q = Qemu(disk, "boot-after-hang", files)
    rb = q.expect(r"\[loader\] ROLLBACK: pending slot A was never confirmed, returning to slot B", 60)
    boot = q.expect(r"\[update\] running system slot (\w), version ([\d.]+)[^\n]*", 60)
    ok = rc == 0 and all(hangs) and bool(rb and boot and boot.group(1) == "B") and q.login()
    _, mk = q.cmd("cat /root/marker.txt") if ok else (None, "")
    case("d2", "update whose system hangs: 3 power cycles use up the tries, the 4th boot is back on slot B, data intact",
         bool(ok) and marker in mk, ["hung on boots 1-3: %s" % hangs] + lines(q.buf, "[loader] state", "ROLLBACK", "[loader] booting", "[update] running") + lines(mk, marker))
    q.kill()

    # (h) redundant boot state: destroy the newest copy, then both
    info = state_of(disk)
    seqs = [int(m) for m in re.findall(r"state copy \d: seq (\d+)", info)]
    newest = seqs.index(max(seqs)) if len(seqs) == 2 else 0
    patch(disk, 0x1000 + 0x1000 * newest, os.urandom(4096))
    q = Qemu(disk, "boot-state1", files)
    boot = q.expect(r"\[update\] running system slot (\w), version ([\d.]+)[^\n]*", 60)
    case("h1", "newest boot state copy destroyed (torn write): boots from the other copy", bool(boot and boot.group(1) == "B"),
         [l for l in info.split("\n") if "state copy" in l] + lines(q.buf, "[loader] state", "[loader] booting", "[update] running"))
    q.kill()
    patch(disk, 0x1000, os.urandom(8192))
    q = Qemu(disk, "boot-state2", files)
    rebuilt = q.expect(r"\[loader\] no valid boot state, rebuilding it from the slots", 60)
    boot = q.expect(r"\[update\] running system slot (\w), version ([\d.]+)[^\n]*", 60)
    ok = bool(rebuilt and boot and boot.group(1) == "B") and q.login()
    _, mk = q.cmd("cat /root/marker.txt") if ok else (None, "")
    case("h2", "both boot state copies destroyed: state rebuilt from the slots, boots slot B, data intact", bool(ok) and marker in mk,
         lines(q.buf, "[loader] no valid", "[loader] state", "[loader] booting", "[update] running", "[update] loader:") + lines(mk, marker))
    q.kill()

    # (i) the running slot modified behind the system's back (offline): must not be started
    with open(disk, "rb") as f:
        slot_b = c3update.parse_super(f.read(4096))["slot_off"][1]
    patch(disk, slot_b + c3update.HDR_SIZE + 0x1000, b"\xde\xad\xbe\xef")
    q = Qemu(disk, "boot-tampered", files)
    rej = q.expect(r"\[loader\] slot B: REJECTED \(payload hash mismatch\)", 60)
    halted = q.expect(r"no bootable system, halted", 30)
    started = q.expect(r"MeoOS \d", 4)
    case("i", "active slot modified offline: the loader refuses to start it (no other valid slot: halts)",
         bool(rej and halted) and started is None, lines(q.buf, "[loader] slot", "FATAL", "halted"))
    q.kill()

    # (j) compatibility: the kernel started directly, without loader, on a plain disk and on the A/B disk
    plain = os.path.join(OUT, "plain.img")
    with open(plain, "wb") as f:
        f.truncate(16 << 20)
    q = Qemu(plain, "boot-plain", kernel=os.path.join(BUILD, "c3os.elf"))
    ok1 = q.expect(r"\[fs\] (littlefs|senfs) mounted on /", 60) is not None and "[update] running" not in q.buf
    q.kill()
    disk2 = os.path.join(OUT, "disk2.img")
    run(C3UPDATE + ["disk", "-o", disk2, v1])
    q = Qemu(disk2, "boot-direct", kernel=os.path.join(BUILD, "c3os.elf"))
    ok2 = q.expect(r"both slots read-only, updates disabled", 60) is not None
    q.kill()
    case("j", "kernel started without the loader: plain disk works as before; on an A/B disk both slots are read-only",
         ok1 and ok2, lines(q.buf, "[update]"))

    # (k) a disk with the old superblock (format 1, 32-bit sizes): refused by the loader and by the
    # kernel, and not one byte of it changes
    old = os.path.join(OUT, "disk-format1.img")
    shutil.copyfile(disk2, old)
    size = os.path.getsize(old)
    sb1 = struct.pack("<8sIIIIII", b"C3OSDISK", 1, 0x100000, 0x1100000, 16 << 20, 0x2100000, size - 0x2100000)
    patch(old, 0, (sb1 + struct.pack("<I", zlib.crc32(sb1))).ljust(64, b"\0"))
    def sha(path):
        return hashlib.sha256(open(path, "rb").read()).hexdigest()
    before = sha(old)
    msg = r"the disk has superblock format 1, format 2 is needed: rebuild the disk image with tools/c3update.py disk"
    q = Qemu(old, "boot-format1-loader")
    l1 = q.expect(r"\[loader\] FATAL: " + msg, 60)
    l2 = q.expect(r"no bootable system, halted", 20)
    started = q.expect(r"MeoOS \d", 4)
    loader_log = lines(q.buf, "[loader] FATAL", "halted")
    q.kill()
    q = Qemu(old, "boot-format1-kernel", kernel=os.path.join(BUILD, "c3os.elf"))
    k1 = q.expect(r"\[update\] " + msg, 60)
    k2 = q.expect(r"\[fs\] no storage on this platform", 30)
    time.sleep(3)                               # time in which a wrong kernel would format the disk
    formatted = "formatting" in q.buf or "mounted on /" in q.buf
    kernel_log = lines(q.buf, "[update]", "[fs]")
    q.kill()
    info = subprocess.run(C3UPDATE + ["info", old], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    case("k", "disk with superblock format 1: loader halts, kernel uses no disk, c3update info refuses it, image unchanged",
         bool(l1 and l2 and k1 and k2) and started is None and not formatted and info.returncode != 0
         and "superblock format 1" in info.stdout and sha(old) == before,
         loader_log + kernel_log + [info.stdout.strip(), "image unchanged: %s" % (before == sha(old))])

    # (k2) a format 2 superblock that is damaged (one bit of a field flipped, CRC no longer right):
    # a disk of ours that cannot be trusted. Loader and kernel refuse it; it is not treated as a blank
    # disk, which the file system would format.
    bad = os.path.join(OUT, "disk-badsuper.img")
    shutil.copyfile(disk2, bad)
    with open(bad, "r+b") as f:
        f.seek(40); b = f.read(1); f.seek(40); f.write(bytes([b[0] ^ 0x10]))      # data_off, bit 4 of its lowest byte
    before = sha(bad)
    msg = r"the disk's superblock \(format 2\) is damaged or inconsistent"
    q = Qemu(bad, "boot-badsuper-loader")
    l1 = q.expect(r"\[loader\] FATAL: " + msg, 60)
    started = q.expect(r"MeoOS \d", 4)
    loader_log = lines(q.buf, "[loader] FATAL", "halted")
    q.kill()
    q = Qemu(bad, "boot-badsuper-kernel", kernel=os.path.join(BUILD, "c3os.elf"))
    k1 = q.expect(r"\[update\] " + msg, 60)
    k2 = q.expect(r"\[fs\] no storage on this platform", 30)
    time.sleep(3)
    formatted = "formatting" in q.buf or "mounted on /" in q.buf
    kernel_log = lines(q.buf, "[update]", "[fs]")
    q.kill()
    case("k2", "disk with a damaged format 2 superblock: loader halts, kernel uses no disk and does not format it, image unchanged",
         bool(l1 and k1 and k2) and started is None and not formatted and sha(bad) == before,
         loader_log + kernel_log + ["image unchanged: %s" % (before == sha(bad))])

    # (k3) a valid superblock on a disk that is smaller than it says (an image that was cut short):
    # the kernel must not hand the disk to the file system either
    short = os.path.join(OUT, "disk-short.img")
    shutil.copyfile(disk2, short)
    with open(short, "r+b") as f:
        f.truncate(os.path.getsize(short) - (8 << 20))
    before = sha(short)
    q = Qemu(short, "boot-short-kernel", kernel=os.path.join(BUILD, "c3os.elf"))
    k1 = q.expect(r"\[update\] the superblock describes a larger disk than this one", 60)
    k2 = q.expect(r"\[fs\] no storage on this platform", 30)
    time.sleep(3)
    formatted = "formatting" in q.buf or "mounted on /" in q.buf
    kernel_log = lines(q.buf, "[update]", "[fs]")
    q.kill()
    case("k3", "superblock describes a larger disk than the one present: kernel uses no disk and does not format it, image unchanged",
         bool(k1 and k2) and not formatted and sha(short) == before, kernel_log + ["image unchanged: %s" % (before == sha(short))])

    # (m) a disk over 4 GB (a sparse 6 GB image: it takes only a few MB on the host). The data
    # partition ends above 4 GB, so the guard, the updater's read path and the file system's device
    # all work with addresses that do not fit in 32 bits. A file LARGER than 4 GB is not tested:
    # the file system of this tree cannot hold one.
    big = os.path.join(OUT, "disk-6g.img")
    run(C3UPDATE + ["disk", "-o", big, "--size-mb", "6144", v1])
    info = state_of(big)
    q = Qemu(big, "boot-6g-1")
    boot = q.expect(r"\[update\] running system slot A, version 0.1.0[^\n]*data partition (\d+) MB", 120)
    ok = bool(boot) and q.login(180)
    rc, wp = q.cmd("update wptest", 120) if ok else (None, "")
    q.cmd("echo %s > /root/big-marker.txt; sync" % marker, 120) if ok else None
    _, df = q.cmd("df") if ok else (None, "")
    q.kill()
    q = Qemu(big, "boot-6g-2")
    again = q.expect(r"\[update\] running system slot A, version 0.1.0", 120)
    ok2 = bool(again) and q.login(180)
    _, mk = q.cmd("cat /root/big-marker.txt") if ok2 else (None, "")
    formatted = "formatting" in q.buf
    q.kill()
    case("m", "6 GB disk: data partition of 6015 MB, write guard and the updater's read path work above 4 GB, data survives a power cycle",
         bool(ok and ok2) and boot.group(1) == "6015" and rc == 0 and "all writes refused" in wp and "BUG" not in wp
         and "read of the disk's last block, at 6143 MB: ok" in wp and marker in mk and not formatted,
         [l for l in info.split("\n") if l.startswith("disk:")] + lines(q.buf, "[update] running")[:1]
         + lines(wp, "end of the data partition", "last block", "wptest:") + lines(df, "/")[:2] + lines(mk, marker))

    # (n) a disk with a write cache that it cannot flush (test build of the driver): the file system
    # says so once at boot, "update status" says what it means for updates, and installing still works.
    # QEMU makes every write durable in this build, so this checks the messages, not any loss of data.
    nf = variant("-noflush", "VBLK_DEFS=-DVBLK_TEST_NO_FLUSH", objects=("drivers/vblk.c.o",))
    nfdisk = os.path.join(OUT, "disk-noflush.img")
    run(C3UPDATE + ["disk", "-o", nfdisk, nf])
    q = Qemu(nfdisk, "boot-noflush", files=[("good", v2)])
    ok = q.login(120)
    said = len(re.findall(r"cannot flush its write cache", q.buf))
    _, st = q.cmd("update status") if ok else (None, "")
    q.cmd("mkdir -p /var/upd") if ok else None
    q.cmd("update fetch good /var/upd/good.upd", 120) if ok else None
    rc, out = q.cmd("update apply /var/upd/good.upd", 180) if ok else (None, "")
    q.kill()
    case("n", "disk that cannot flush: announced once at boot, explained in update status, an update is still installed",
         bool(ok) and said == 1 and "[fs] this disk cannot flush its write cache" in q.buf
         and "disk: WARNING: this disk cannot flush its write cache: an update that is being installed may be lost on a power cut" in st
         and rc == 0 and "installed" in out,
          lines(q.buf, "cannot flush")[:3] + lines(out, "update: installed", "[update] version 0.2.0 installed"))

    # an ordinary system with a short trial period, so that three failed tries do not take five minutes
    vshort = variant("-short", "VERSION=" + V2, "UPDATE_DEFS=-DUPDATE_CONFIRM_TIMEOUT_MS=15000")
    data_volume_cases(v1, vshort, v2)
    migrate_cases(v1, write("big.upd", big_image(seed, payload2)))
    summary()

def big_image(seed, payload):
    """A bootable version V2 that does not fit a 16 MB slot: the system followed by zeros, which the loader
    puts where the kernel clears its own memory anyway."""
    import c3update, c3version
    return c3update.build_image(seed, payload.ljust(17 << 20, b"\0"), c3version.number(V2), "MeoOS-%s-big" % V2)

def migrate_cases(v1, big):
    """A disk with 16 MB slots: it refuses a larger update; moved by "c3update.py migrate" it takes it."""
    old, new = os.path.join(OUT, "disk-slot16.img"), os.path.join(OUT, "disk-moved.img")
    if os.path.getsize(v1) > 16 << 20:
        print("SKIP  s1-s3 (16 MB slots): the system image no longer fits one, so no such disk can be made")
        return
    run(C3UPDATE + ["disk", "-o", old, "--slot-mb", "16", "--size-mb", "128", v1])
    marker = "moved-%s" % hashlib.sha256(os.urandom(8)).hexdigest()[:12]
    q = Qemu(old, "boot-slot16", files=[("big", big)])
    if not q.login(120):
        abort("no login on the disk with 16 MB slots", lines(q.buf, "[loader]", "[update]")[-8:])
    for c in ("mkdir -p /var/upd", "echo %s > /root/marker.txt" % marker, "update fetch big /var/upd/big.upd"):
        rc, out = q.cmd(c, 300)
        if rc != 0:
            abort("disk with 16 MB slots: %s" % c, lines(out, "update:"))
    rc, out = q.cmd("update apply /var/upd/big.upd", 180)
    q.cmd("sync", 120)
    q.kill()
    case("s1", "16 MB slots: a larger update is refused with both sizes and the tool that moves the disk",
         rc != 0 and "slots of 16 MB" in out and "tools/c3update.py migrate" in out, lines(out, "update:"))

    try: os.remove(new)         # left by an earlier run; migrate never replaces a file
    except FileNotFoundError: pass
    moved = run(C3UPDATE + ["migrate", "-o", new, old])
    q = Qemu(new, "boot-moved")
    boot = q.expect(r"\[update\] running system slot A, version 0.1.0", 120)
    ok = bool(boot) and q.login(120)
    _, mk = q.cmd("cat /root/marker.txt") if ok else (None, "")
    case("s2", "the moved disk boots the same system and holds its data", ok and marker in mk,
         moved.split("\n")[:1] + lines(q.buf, "[loader] booting", "[update] running")[:2] + lines(mk, marker))
    if not ok:
        abort("the moved disk does not boot")
    q.pos = len(q.buf)
    q.send("update apply /var/upd/big.upd -r")
    boot = q.expect(r"\[update\] running system slot B, version 0.2.0[^\n]*ON TRIAL", 300)
    after_boot = q.pos
    conf = q.expect(r"\[update\] slot B \(version 0.2.0\) confirmed healthy", 120)
    q.pos = after_boot
    ok = bool(boot and conf) and q.login(120)
    _, mk = q.cmd("cat /root/marker.txt") if ok else (None, "")
    case("s3", "the moved disk takes an update larger than 16 MB, which is confirmed; data kept", ok and marker in mk,
         lines(q.buf, "[update] version 0.2.0 installed", "[loader] slot B", "confirmed healthy") + lines(mk, marker))
    q.kill()

def data_volume_cases(v1, vshort, v2):
    """The health check and the data partition: a trial slot is confirmed only with the volume mounted."""
    def staged(name, image):
        """A new disk on which 'image' is installed and pending; the machine is off."""
        disk = os.path.join(OUT, "disk-%s.img" % name)
        run(C3UPDATE + ["disk", "-o", disk, "--size-mb", "512", v1])
        q = Qemu(disk, "boot-%s-install" % name, files=[("next", image)])
        if not q.login(120):
            abort("no login on the new disk for case %s" % name, lines(q.buf, "[update]", "[fs]")[-8:])
        for c in ("mkdir -p /var/upd", "update fetch next /var/upd/next.upd", "update apply /var/upd/next.upd", "sync"):
            rc, out = q.cmd(c, 180)
            if rc != 0:
                abort("case %s: %s" % (name, c), lines(out, "update:"))
        q.kill()
        return disk

    def data_area(disk):
        with open(disk, "rb") as f:
            f.seek(40)
            return struct.unpack("<QQ", f.read(16))         # data_off, data_size of the superblock

    def fill_data(disk, pattern):
        off, size = data_area(disk)
        patch(disk, off, (pattern * (size // len(pattern) + 1))[:size])

    def data_sha(disk):
        off, size = data_area(disk)
        with open(disk, "rb") as f:
            f.seek(off)
            return hashlib.sha256(f.read(size)).hexdigest()

    # (o) a data partition that holds something this system cannot mount. The trial is not confirmed
    # and rolls back; the old slot cannot mount it either, stays up, and nobody writes to the volume.
    disk = staged("novolume", vshort)
    fill_data(disk, b"not a file system ")
    before = data_sha(disk)
    q = Qemu(disk, "boot-novolume")
    tries = []
    for i in range(3):
        m = q.expect(r"\[loader\] trying pending slot B[^\n]*", 120)
        f = q.expect(r"It was NOT changed and is not used", 60)
        # the reason must be the volume: a slow host alone would also run into the 15 s
        why = q.expect(r"\[update\] the data volume is not mounted: this system cannot be confirmed", 90)
        t = q.expect(r"\[update\] trial slot B did not become healthy in 15 s: restarting", 30)
        tries.append(bool(m and f and why and t))
        if not t:
            break
    rb = q.expect(r"\[loader\] ROLLBACK: pending slot B was never confirmed, returning to slot A", 90) if all(tries) else None
    boot = q.expect(r"\[update\] running system slot (\w), version ([\d.]+)[^\n]*", 60) if rb else None
    up = bool(boot and boot.group(1) == "A" and "ON TRIAL" not in boot.group(0) and q.expect(r"login: ", 60))
    said = lines(q.buf, "did not become healthy", "data volume is not mounted", "ROLLBACK", "confirmed healthy", "[update] running")[-6:]
    confirmed = "(version 0.2.0) confirmed healthy" in q.buf      # the rollback message has those words too
    q.kill()
    q = Qemu(disk, "boot-novolume-again")
    boot = q.expect(r"\[update\] running system slot (\w), version ([\d.]+)[^\n]*", 60)
    again = bool(boot and boot.group(1) == "A" and "ON TRIAL" not in boot.group(0) and q.expect(r"login: ", 60))
    formatted = "formatting" in q.buf
    q.kill()
    same = data_sha(disk) == before
    case("o", "trial system that cannot mount the data volume: never confirmed, 3 tries, rollback; the old slot stays bootable, volume unchanged",
         all(tries) and bool(rb) and up and again and not confirmed and not formatted and same,
         ["tries that ended as not healthy: %s; confirmed: %s" % (tries, confirmed)] + said + ["data partition unchanged: %s" % same])

    # (o2) a blank data partition is formatted by the trial system, which is then confirmed
    disk = staged("blankvolume", v2)
    fill_data(disk, b"\0")
    q = Qemu(disk, "boot-blankvolume")
    f = q.expect(r"blank disk, formatting", 120)
    conf = q.expect(r"\[update\] slot B \(version 0.2.0\) confirmed healthy", 120)
    case("o2", "trial system on a blank data partition: formats it and is confirmed", bool(f and conf),
         lines(q.buf, "[loader] trying", "blank disk", "mounted on /", "confirmed healthy"))
    q.kill()

def summary():
    bad = [r for r in results if not r[2]]
    log("\n== %d of %d cases passed%s" % (len(results) - len(bad), len(results),
        "" if not bad else "; FAILED: " + ", ".join(r[0] for r in bad)))
    log("== console logs: %s" % OUT)
    sys.exit(1 if bad else 0)

if __name__ == "__main__":
    main()
    abort("the run ended without its summary")      # main() always leaves through summary() or abort()
