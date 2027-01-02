#!/usr/bin/env python3
"""Hardware clock tests on QEMU: the time at boot without a network, and writing the time back.

    tools/rtc-test.py [build dir]          (default: build-arm64)

Boots the kernel of the build directory three times in a headless QEMU without a network device, one
QEMU at a time, and drives MeoOS over the serial console: with the host's time in the hardware clock,
with "-rtc base=2030-01-01T00:00:00", and with a date before the build. Each case prints PASS or FAIL
with the console lines that decided it; console logs are in <build dir>/rtc-test/.

Exit status: 0 only if every case passed; 1 if a case failed; 2 if the run could not be set up
("SETUP FAILED: <step>"). Needs qemu-system-aarch64 and python3; the kernel must be built already.
Uses no network port. See docs/system/time.md."""
import atexit, calendar, os, re, subprocess, sys, threading, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = sys.argv[1] if len(sys.argv) > 1 else "build-arm64"
OUT = os.path.join(BUILD, "rtc-test")
QEMU = os.environ.get("QEMU", "qemu-system-aarch64")
PROMPT = r"root@meoos:[^#]*# "
MONTHS = ["Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"]

results = []
running = []        # QEMU processes that are still up; none may outlive the script

def log(msg):
    print(msg, flush=True)

def abort(step):
    log("\nSETUP FAILED: %s" % step)
    sys.exit(2)

@atexit.register
def stop_qemu():
    for p in running:
        if p.poll() is None:
            p.kill()

class Qemu:
    """One QEMU process without a network device; the console is a pipe."""
    def __init__(self, name, rtc=None):
        self.buf = ""
        self.pos = 0
        self.logf = open(os.path.join(OUT, name + ".log"), "w")
        disk = os.path.join(OUT, name + ".img")
        with open(disk, "wb") as f:
            f.truncate(64 << 20)
        args = [QEMU, "-M", "virt,gic-version=2", "-cpu", "cortex-a57", "-m", "128M",
                "-kernel", os.path.join(BUILD, "c3os.elf"),
                "-device", "ramfb", "-device", "virtio-keyboard-device", "-device", "virtio-tablet-device",
                "-global", "virtio-mmio.force-legacy=false",
                "-drive", "file=%s,if=none,format=raw,id=hd0" % disk, "-device", "virtio-blk-device,drive=hd0",
                "-device", "virtio-rng-device", "-display", "none", "-serial", "stdio", "-monitor", "none"]
        if rtc:
            args += ["-rtc", "base=" + rtc]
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

    def login(self, timeout=120):
        if not self.expect(r"login: ", timeout):
            abort("no login prompt")
        time.sleep(0.5)
        self.send("root")
        if not self.expect(PROMPT, 20):
            abort("no shell prompt after the login")

    def cmd(self, line, timeout=30):
        """Run a shell command; returns (exit status, its output)."""
        start = len(self.buf)
        self.pos = start
        self.send(line + "; echo __rc=$?")
        m = self.expect(r"__rc=(-?\d+)", timeout)
        self.expect(PROMPT, 5)
        return (int(m.group(1)) if m else None), self.buf[start:]

    def quit(self):
        if self.p.poll() is None:
            self.p.kill()
            self.p.wait()
        self.logf.close()

def lines(text, *needles):
    seen = []
    for l in text.split("\n"):
        l = l.strip()
        if l and any(n in l for n in needles) and "__rc" not in l and "; echo" not in l and l not in seen:
            seen.append(l)
    return seen

def case(tag, title, ok, evidence=()):
    results.append((tag, title, ok))
    log("%s  (%s) %s" % ("PASS" if ok else "FAIL", tag, title))
    for l in evidence:
        log("        | " + l)

def utc_seconds(text):
    """Seconds since 1970 of the first "Fri Dec 18 10:53:02 UTC 2026" in the text, or None"""
    m = re.search(r"[A-Z][a-z]{2} ([A-Z][a-z]{2}) +(\d+) (\d+):(\d+):(\d+) UTC (\d{4})", text)
    if not m:
        return None
    return calendar.timegm((int(m.group(6)), MONTHS.index(m.group(1)) + 1, int(m.group(2)),
                            int(m.group(3)), int(m.group(4)), int(m.group(5))))

def main():
    os.chdir(ROOT)
    os.makedirs(OUT, exist_ok=True)
    if not os.path.exists(os.path.join(BUILD, "c3os.elf")):
        abort("no kernel in %s: build it first (make SOC=qemu-virt BUILD=%s)" % (BUILD, BUILD))

    # ---- the host's time, no network ----
    q = Qemu("host-time")
    q.login()
    boot = q.buf
    rc, text = q.cmd("date -u")
    host = time.time()
    guest = utc_seconds(text.split("echo", 1)[-1])
    case("boot", "the time is known at boot without a network",
         "[clock] time from the hardware clock:" in boot and rc == 0 and guest is not None and abs(guest - host) <= 5,
         lines(boot, "[clock]") + lines(text, "UTC") + ["host - guest = %.1f s" % (host - guest if guest else float("nan"))])
    rc, text = q.cmd("hwclock")
    hw = utc_seconds(text)
    case("hwclock", "hwclock shows the hardware clock", rc == 0 and hw is not None and abs(hw - time.time()) <= 5, lines(text, "UTC"))
    start = len(q.buf)
    rc, _ = q.cmd('date -u -s "%s"' % time.strftime("%Y-%m-%d %H:%M:%S", time.gmtime(time.time() + 1)))
    case("nodrift", "a setting within two seconds does not write the hardware clock",
         rc == 0 and "hardware clock set" not in q.buf[start:], lines(q.buf[start:], "[clock]"))
    q.quit()

    # ---- a hardware clock set to 2030; writing back ----
    q = Qemu("y2030", "2030-01-01T00:00:00")
    q.login()
    boot = q.buf
    rc, text = q.cmd("date -u")
    guest = utc_seconds(text.split("echo", 1)[-1])
    base = calendar.timegm((2030, 1, 1, 0, 0, 0))
    case("base", "the system shows the date of the hardware clock (-rtc base=2030-01-01)",
         guest is not None and 0 <= guest - base < 300 and "Jan  1" in text and "2030" in text, lines(boot, "[clock]") + lines(text, "UTC"))
    start = len(q.buf)
    rc, _ = q.cmd('date -u -s "2031-05-06 07:08:09"')
    rc2, text = q.cmd("hwclock")
    hw = utc_seconds(text)
    want = calendar.timegm((2031, 5, 6, 7, 8, 9))
    case("writeback", "setting the time writes the hardware clock when it differs by more than 2 s",
         rc == 0 and "[clock] hardware clock set" in q.buf[start:] and hw is not None and 0 <= hw - want < 30,
         lines(q.buf[start:], "[clock]") + lines(text, "UTC"))
    q.pos = len(q.buf)
    start = len(q.buf)
    q.send("reboot")
    q.login()
    rc, text = q.cmd("date -u")
    guest = utc_seconds(text.split("echo", 1)[-1])
    case("reboot", "the written time is the time after a reboot",
         guest is not None and 0 <= guest - want < 300, lines(q.buf[start:], "[clock]") + lines(text, "UTC"))
    q.quit()

    # ---- a clock that cannot be right ----
    q = Qemu("y2001", "2001-01-01T00:00:00")
    q.login()
    boot = q.buf
    rc, text = q.cmd("date -u")
    rc2, text2 = q.cmd("hwclock")
    case("implausible", "a hardware clock before the build date is not believed",
         "holds no usable time" in boot and rc != 0 and "not set" in text and rc2 != 0 and "no usable time" in text2,
         lines(boot, "[clock]") + lines(text + text2, "date:", "hwclock:"))
    rc, _ = q.cmd("hwclock -w")
    case("unset", "hwclock -w refuses while the system time is not set", rc != 0)
    q.quit()

    failed = [r for r in results if not r[2]]
    log("\n== %d cases, %d failed; console logs: %s" % (len(results), len(failed), OUT))
    sys.exit(1 if failed else 0)

if __name__ == "__main__":
    main()
