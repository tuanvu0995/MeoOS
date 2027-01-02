#!/usr/bin/env python3
"""Alarm table tests on QEMU: relative and wall-clock alarms, the clock being set, a reboot, missed alarms.

    tools/alarm-test.py [build dir]          (default: build-arm64)

Builds an image with the C test programs of user/tests in <build dir>-tests (make TESTS=1, with
ALARM_TEST_JOBS jobs, default 2): the case "process" runs the program alarmtest, which a normal image does
not contain. Boots that kernel on a fresh disk in a headless QEMU and drives MeoOS over the serial console
with the "alarm", "date" and "notify" commands. Each case prints PASS or FAIL with the console lines that
decided it; the full console log is <build dir>-tests/alarm-test/console.log. About four minutes.

The clock must be unknown at boot. The machine gets no network device, and its hardware clock is started
in the year 2001 (-rtc base=...), a time the system does not believe (kernel/rtc.c), so the test runs the
same on a system with and without a hardware clock driver. The last case boots the normal image
(<build dir>, built here as well) on the same disk: it has no alarmtest, so the alarms that program left
must disappear. With one, the time that "date -s" sets is
written to that clock and is known again after a reboot; the reboot cases accept both.

Alert alarms are answered here with "alarm stop" and "alarm snooze", which do what the buttons of the
notification do: nothing clicks, so the buttons themselves are checked by hand. ALARM_TEST_SLOW=1 adds the
five-minute ring timeout.

Exit status: 0 only if every case passed; 1 if a case failed; 2 if the run could not be set up
("SETUP FAILED: <step>"). Needs qemu-system-aarch64, the cross compiler and python3. Uses no network port.
See docs/system/alarms.md."""
import atexit, os, re, subprocess, sys, threading, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PLAIN = (sys.argv[1] if len(sys.argv) > 1 else "build-arm64").rstrip("/")     # the normal image, without test programs
BUILD = PLAIN + "-tests"
JOBS = os.environ.get("ALARM_TEST_JOBS", "2")
OUT = os.path.join(BUILD, "alarm-test")
QEMU = os.environ.get("QEMU", "qemu-system-aarch64")
PROMPT = r"root@meoos:[^#]*# "

results = []
running = []        # QEMU processes that are still up; none may outlive the script

def log(msg):
    print(msg, flush=True)

def abort(step):
    log("\nSETUP FAILED: %s" % step)
    log("== %d cases ran before that; console log: %s" % (len(results), OUT))
    sys.exit(2)

@atexit.register
def stop_qemu():
    for p in running:
        if p.poll() is None:
            p.kill()

class Qemu:
    """One QEMU process on a disk image; the console is a pipe."""
    def __init__(self, disk, build=None):
        self.buf = ""
        self.pos = 0
        self.logf = open(os.path.join(OUT, "console.log"), "a" if build else "w")
        args = [QEMU, "-M", "virt,gic-version=2", "-cpu", "cortex-a57", "-smp", os.environ.get("QEMU_SMP", "2"), "-m", "128M",
                "-kernel", os.path.join(build or BUILD, "c3os.elf"),
                "-device", "ramfb", "-device", "virtio-keyboard-device", "-device", "virtio-tablet-device",
                "-global", "virtio-mmio.force-legacy=false",
                "-drive", "file=%s,if=none,format=raw,id=hd0" % disk, "-device", "virtio-blk-device,drive=hd0",
                "-device", "virtio-rng-device", "-rtc", "base=2001-01-01T00:00:00",
                "-display", "none", "-serial", "stdio", "-monitor", "none"]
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

    def login(self, timeout=60):
        if not self.expect(r"login: ", timeout):
            return False
        time.sleep(0.5)
        self.send("root")
        return self.expect(PROMPT, 20) is not None

    def cmd(self, line, timeout=30):
        """Run a shell command; returns (exit status, its output)."""
        start = len(self.buf)
        self.pos = start
        self.send(line + "; echo __rc=$?")
        m = self.expect(r"__rc=(-?\d+)", timeout)
        self.expect(PROMPT, 5)
        return (int(m.group(1)) if m else None), self.buf[start:]

    def since(self, start):
        return self.buf[start:]


def lines(text, *needles):
    seen = []
    for l in text.split("\n"):
        l = l.strip()
        if l and any(n in l for n in needles) and "__rc" not in l and l not in seen:
            seen.append(l)
    return seen

def case(tag, title, ok, evidence=()):
    results.append((tag, title, ok))
    log("%s  (%s) %s" % ("PASS" if ok else "FAIL", tag, title))
    for l in evidence:
        log("        | " + l)

def out(q, command):
    """The output lines of a command, without the echoed command line"""
    _, text = q.cmd(command)
    return [l.strip() for l in text.split("\n")[1:] if l.strip() and "__rc" not in l]

def alarms(q):
    """{key: [kind, state, rest of the line]} from the alarm command"""
    rows = {}
    for l in out(q, "alarm"):
        f = l.split(None, 3)
        if len(f) >= 3:
            rows[f[0]] = [f[1], f[2], f[3] if len(f) > 3 else ""]
    return rows

def wait_state(q, key, state, timeout):
    """Wait until the alarm command lists the key in that state; returns the state seen last (None: not listed)"""
    end = time.time() + timeout
    while True:
        row = alarms(q).get(key)
        if (row and row[1] == state) or time.time() > end:
            return row[1] if row else None
        time.sleep(1)

def wait_notice(q, text, timeout):
    """Wait until "notify list" shows the text; returns the matching lines"""
    end = time.time() + timeout
    while True:
        hit = [l for l in out(q, "notify list") if text in l]
        if hit or time.time() > end:
            return hit
        time.sleep(1)

def main():
    os.chdir(ROOT)
    os.makedirs(OUT, exist_ok=True)
    for build, extra in ((BUILD, ["TESTS=1"]), (PLAIN, [])):
        made = subprocess.run(["nice", "make", "SOC=qemu-virt", "-j" + JOBS, "BUILD=" + build] + extra,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        if made.returncode:
            log(made.stdout[-3000:])
            abort("the build of %s failed" % build)
    disk = os.path.join(OUT, "disk.img")
    with open(disk, "wb") as f:
        f.truncate(64 << 20)
    q = Qemu(disk)
    if not q.login(120):
        abort("first boot: no login prompt")
    time.sleep(2)
    rc, text = q.cmd("date")
    if rc == 0:
        abort("the clock is already set at boot although the hardware clock was started in 2001")

    # ---- without a clock ----
    rc, _ = q.cmd('alarm in 4 tea "Tea is ready" "Four seconds"')
    listed = alarms(q)
    hit = wait_notice(q, "Tea is ready", 12)
    case("relative", "a relative alarm fires while the clock is unknown, and is then gone",
         rc == 0 and listed.get("tea", [""])[:2] == ["in", "armed"] and hit and "alarm" in hit[0] and "Four seconds" in hit[0]
         and "tea" not in alarms(q), ["listed: %s" % listed.get("tea")] + hit)
    q.cmd('alarm in 500 lost "Lost countdown"')
    q.pos = len(q.buf)
    q.send("reboot")
    if not q.login(120):
        abort("no login prompt after the first reboot")
    time.sleep(2)
    hit = wait_notice(q, "Lost countdown", 10)
    case("lost", "a countdown that was set without a clock is reported as missed after a reboot",
         bool(hit) and "Missed alarm" in hit[0] and "lost" not in alarms(q), hit)
    q.cmd('alarm at "2030-01-01 00:01:00" newyear "New year"')
    listed = alarms(q)
    case("noclock", "a wall-clock alarm waits for the clock", listed.get("newyear", ["", ""])[1] == "no-clock",
         ["newyear: %s" % listed.get("newyear")])
    rc1, t1 = q.cmd('alarm in 5 Bad_Key "x"')
    rc2, t2 = q.cmd("alarm cancel nosuch")
    rc3, _ = q.cmd('alarm in 0 zero "x"')
    case("invalid", "bad keys, bad times and unknown keys are refused",
         rc1 != 0 and "not valid" in t1 and rc2 != 0 and "no alarm with that key" in t2 and rc3 != 0, lines(t1 + t2, "alarm:"))

    # ---- the clock is set ----
    q.cmd('date -u -s "2030-01-01 00:00:52"')
    listed = alarms(q)
    hit = wait_notice(q, "New year", 20)
    _, when = q.cmd("date -u")
    case("clockset", "setting the clock arms it, and it fires at its time",
         listed.get("newyear", ["", ""])[1] == "armed" and "00:01:00" in listed["newyear"][2] and bool(hit)
         and re.search(r"00:01:[01]\d UTC 2030", when) is not None, ["listed: %s" % listed.get("newyear")] + hit + lines(when, "UTC"))
    q.cmd('alarm in 300 same "First title"')
    q.cmd('alarm in 300 same "Second title"')
    q.cmd('alarm in 300 gone "To be cancelled"')
    rc, _ = q.cmd("alarm cancel gone")
    listed = alarms(q)
    case("replace", "set replaces by key; cancel removes",
         rc == 0 and "gone" not in listed and "Second title" in listed.get("same", ["", "", ""])[2], ["same: %s" % listed.get("same")])
    q.cmd("notify mute alarm")
    q.cmd('alarm in 2 quiet "Nobody hears this"')
    time.sleep(5)
    shown = [l for l in out(q, "notify list") if "Nobody hears" in l]
    listed = alarms(q)
    q.cmd("notify unmute alarm")
    time.sleep(2)               # settings are written a moment after they change; a reboot does not wait for it
    case("muted", "an alarm of a muted app is dropped without a notification", not shown and "quiet" not in listed)

    # ---- the clock jumps under a countdown ----
    q.cmd('date -u -s "2030-01-01 00:05:00"')
    q.cmd('alarm in 20 forward "Countdown forward"')
    q.cmd('date -u -s "2030-01-01 01:05:00"')
    early = wait_notice(q, "Countdown forward", 5)
    kept = "forward" in alarms(q)
    hit = wait_notice(q, "Countdown forward", 30)
    case("jump-forward", "setting the clock past the end of a countdown does not end it",
         not early and kept and bool(hit) and "Missed" not in hit[0], early + hit)
    q.cmd('alarm in 20 backward "Countdown backward"')
    q.cmd('date -u -s "2030-01-01 00:05:00"')
    q.cmd("settings set time.zone +05:00")
    hit = wait_notice(q, "Countdown backward", 35)
    case("jump-backward", "setting the clock back or changing the zone does not lengthen a countdown",
         bool(hit) and "Missed" not in hit[0], hit)
    q.cmd('settings set time.zone +00:00')

    # ---- alert alarms: ringing, snooze, stop (answered with the alarm command, as the buttons would) ----
    q.cmd('alarm alert 2 1 wake "Wake up"')
    rings = wait_state(q, "wake", "ringing", 10)
    shown = wait_notice(q, "Wake up", 5)
    rc, _ = q.cmd("alarm snooze wake")
    snoozed = alarms(q).get("wake")
    case("ring", "an alert alarm rings: it stays listed as ringing and is shown", rings == "ringing" and bool(shown), shown)
    case("snooze", "snooze: listed as snoozed with the time it rings again",
         rc == 0 and snoozed is not None and snoozed[1] == "snoozed" and "UTC 2030" in snoozed[2], ["wake: %s" % snoozed])
    again = wait_state(q, "wake", "ringing", 80)
    rc, _ = q.cmd("alarm stop wake")
    case("stop", "it rings again after the snooze minute, and stop ends it",
         again == "ringing" and rc == 0 and "wake" not in alarms(q), ["after the snooze: %s" % again])
    q.cmd('alarm alert 2 0 plain "No snooze"')
    r1 = wait_state(q, "plain", "ringing", 10)
    rc1, t1 = q.cmd("alarm snooze plain")
    q.cmd('alarm in 9000 calm "Not ringing"')
    rc2, t2 = q.cmd("alarm stop calm")
    rc3, _ = q.cmd("alarm cancel plain")
    listed = alarms(q)
    case("norings", "snooze is refused without a snooze time, stop is refused for an alarm that does not ring, "
         "cancel ends a ringing one",
         r1 == "ringing" and rc1 != 0 and "cannot snooze" in t1 and rc2 != 0 and rc3 == 0 and "plain" not in listed
         and listed.get("calm", ["", ""])[1] == "armed", lines(t1 + t2, "alarm:"))
    q.cmd("alarm cancel calm")
    q.cmd('alarm alert 2 0 twice "First"')
    r1 = wait_state(q, "twice", "ringing", 10)
    q.cmd('alarm in 9000 twice "Replaced"')
    listed = alarms(q).get("twice")
    case("replace-ringing", "replacing a ringing alarm ends the ringing",
         r1 == "ringing" and listed is not None and listed[1] == "armed" and "Replaced" in listed[2], ["twice: %s" % listed])
    q.cmd("alarm cancel twice")
    if os.environ.get("ALARM_TEST_SLOW"):
        q.cmd('alarm alert 2 0 ignored "Nobody answers"')
        wait_state(q, "ignored", "ringing", 10)
        log("       ... waiting five minutes for the ring timeout")
        end = time.time() + 330
        while time.time() < end and "ignored" in alarms(q):
            time.sleep(10)
        hit = [l for l in out(q, "notify list") if "Missed" in l and "Nobody answers" in l]
        case("timeout", "an alert alarm that nobody answers for five minutes becomes a missed one",
             "ignored" not in alarms(q) and bool(hit), hit)
    q.cmd('alarm alert 2 0 asleep "Rang at the reboot"')
    wait_state(q, "asleep", "ringing", 10)

    # ---- a reboot ----
    q.cmd('alarm at "2030-01-01 00:20:00" later "After the reboot"')
    q.cmd('alarm in 600 soon "Ten minutes"')
    q.cmd('alarm in 600 labelled "Alarm" "Take the bread out"')      # as Clock: a kind, and the user's label
    before = alarms(q)
    q.pos = len(q.buf)
    q.send("reboot")
    if not q.login(120):
        abort("no login prompt after the second reboot")
    time.sleep(2)
    after = alarms(q)
    # with a hardware clock driver the time set above came back with the reboot; without one it is unknown
    known, _ = q.cmd("date")
    want = "armed" if known == 0 else "no-clock"
    case("reboot", "alarms are still there after a reboot (armed if the clock is known, else waiting for it)",
         all(k in after and after[k][1] == want for k in ("later", "soon", "same")),
         ["clock after the reboot: %s" % ("known" if known == 0 else "unknown")] + ["%s: %s" % (k, v) for k, v in after.items()])
    q.cmd('date -u -s "2030-01-01 00:19:54"')
    hit = wait_notice(q, "After the reboot", 20)
    missed = wait_notice(q, "Ten minutes", 10)
    labelled = wait_notice(q, "Take the bread out", 10)
    listed = alarms(q)
    case("after", "after the clock is set, the stored alarm fires at its time", bool(hit) and "later" not in listed, hit)
    rang = wait_notice(q, "Rang at the reboot", 10)
    case("ring-reboot", "an alarm that was ringing when the system restarted is reported as missed",
         bool(rang) and "Missed" in rang[0] and "asleep" not in listed, rang)
    case("missed", "an alarm whose time passed while the system was off is shown as missed, with its time",
         bool(missed) and re.search(r"Missed 00:1\d: Ten minutes", missed[0]) is not None and "soon" not in listed, missed)
    case("missed-label", "a missed alarm with a body shows the body, as the ringing one does, not the title",
         bool(labelled) and re.search(r"Missed 00:1\d: Take the bread out", labelled[0]) is not None, labelled)

    # ---- repeating ----
    q.cmd('date -u -s "2030-01-01 02:00:50"')
    q.cmd('alarm daily 02:01 daily "Every day"')
    first = alarms(q).get("daily")
    hit = wait_notice(q, "Every day", 25)
    second = alarms(q).get("daily")
    case("daily", "a repeating alarm fires and moves to the next day",
         first is not None and "Jan  1 02:01:00" in first[2] and bool(hit) and second is not None and "Jan  2 02:01:00" in second[2],
         ["before: %s" % first, "after: %s" % second] + hit)
    q.cmd("echo +02:00 > /etc/timezone; date")
    time.sleep(2)
    moved = alarms(q).get("daily")
    case("zone", "a zone change moves the repeating alarm (02:01 local is 00:01 UTC)",
         moved is not None and "02:01:00 +02" in moved[2], ["after the zone change: %s" % moved])

    # ---- the four calls from a process ----
    q.cmd('alarm in 9000 other "Of another app"')
    rc, text = q.cmd("alarmtest", 60)
    mine = alarms(q)
    case("process", "a program uses the alarm system calls, and sees only its own alarms",
         rc == 0 and "alarmtest: all ok" in text and "FAIL" not in text and "other" in mine
         and not any(k == "one" or k.startswith("fill-") for k in mine),
         lines(text, "FAIL", "alarmtest:", "not found") + ["alarms of the alarm command afterwards: %s" % " ".join(sorted(mine))])
    q.cmd("alarm cancel other")

    # ---- limits ----
    q.cmd("for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17; do alarm in 9000 fill-$i t; done")
    rc, text = q.cmd('alarm in 9000 one-more "t"')
    count = len(alarms(q))
    case("limit", "an app holds at most 16 alarms", rc != 0 and "too many alarms" in text and count == 16, ["entries: %d" % count] + lines(text, "alarm:"))

    # ---- the program that owns an alarm is gone: the normal image has no alarmtest ----
    q.cmd("for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16; do alarm cancel fill-$i; done")
    q.cmd('alarm in 9000 keeper "Of a program that stays"')
    rc, text = q.cmd("alarmtest leave")
    time.sleep(8)                       # past the file system's commit, about every 5 s
    q.p.kill()
    q.p.wait()
    q = Qemu(disk, PLAIN)
    if not q.login(120):
        abort("the normal image did not boot on the test disk")
    boot = q.buf
    time.sleep(25)                      # "left-soon" would have fired by now
    shown = [l for l in out(q, "notify list") if "Left behind" in l]
    rc2, _ = q.cmd("alarmtest")
    kept = alarms(q)
    case("owner-gone", "alarms of a program that no longer exists are dropped unseen; others stay",
         rc == 0 and rc2 != 0 and "[alarm] alarmtest is no longer installed" in boot and not shown and "keeper" in kept,
         lines(boot, "[alarm]") + ["shown: %s" % shown, "alarms of the alarm command: %s" % " ".join(sorted(kept))])

    q.p.kill()
    q.p.wait()
    failed = [r for r in results if not r[2]]
    log("\n== %d cases, %d failed; console log: %s" % (len(results), len(failed), os.path.join(OUT, "console.log")))
    sys.exit(1 if failed else 0)

if __name__ == "__main__":
    main()
