#!/usr/bin/env python3
"""Service manager tests on QEMU: service files, start order, restart delays, timers, start on demand, the
"service" command.

    tools/svc-test.py [build dir]          (default: build-arm64)

Boots the kernel of the build directory on a fresh disk in a headless QEMU and drives MeoOS over the
serial console. Each case prints PASS or FAIL with the console lines that decided it; the full console
log is <build dir>/svc-test/console.log. The run takes about six minutes, most of it waiting for a
service that keeps ending to use up its ten tries.

Exit status: 0 only if every case passed; 1 if a case failed; 2 if the run could not be set up
("SETUP FAILED: <step>").

It builds an image with the C test programs of user/tests in <build dir>-tests (make TESTS=1, with
$SVC_TEST_JOBS jobs, default 2) and boots that one: the cases about programs run "chello". Needs
qemu-system-aarch64, the cross compiler and python3. The guest's web server is
reached at 127.0.0.1:$SVC_TEST_HTTP_PORT (default 54080), a test service at the port after it and the SSH
server at the one after that. The disk image and
every other file it writes are below <build dir>/svc-test. See docs/system/services.md."""
import atexit, os, re, socket, subprocess, sys, threading, time, urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
IMAGE = os.environ.get("C3_TEST_IMAGE")      # the image of a test round (tools/test-round.py): nothing to build
BUILD = IMAGE or (sys.argv[1] if len(sys.argv) > 1 else "build-arm64").rstrip("/") + "-tests"
JOBS = os.environ.get("SVC_TEST_JOBS", "2")
OUT = os.path.join(BUILD, "svc-test")
QEMU = os.environ.get("QEMU", "qemu-system-aarch64")
HTTP_PORT = int(os.environ.get("SVC_TEST_HTTP_PORT", "54080"))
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
    def __init__(self, disk):
        self.buf = ""
        self.pos = 0
        self.logf = open(os.path.join(OUT, "console.log"), "w")
        args = [QEMU, "-M", "virt,gic-version=2", "-cpu", "cortex-a57", "-smp", os.environ.get("QEMU_SMP", "2"), "-m", "128M",
                "-kernel", os.path.join(BUILD, "c3os.elf"),
                "-device", "ramfb", "-device", "virtio-keyboard-device", "-device", "virtio-tablet-device",
                "-global", "virtio-mmio.force-legacy=false",
                "-drive", "file=%s,if=none,format=raw,id=hd0" % disk, "-device", "virtio-blk-device,drive=hd0",
                "-netdev", "user,id=n0,hostfwd=tcp:127.0.0.1:%d-:80,hostfwd=tcp:127.0.0.1:%d-:8081,hostfwd=tcp:127.0.0.1:%d-:22"
                % (HTTP_PORT, HTTP_PORT + 1, HTTP_PORT + 2),
                "-device", "virtio-net-device,netdev=n0", "-device", "virtio-rng-device",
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
    """The console lines that contain one of the needles (for the report)."""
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

def table(q):
    """/proc/services as {name: {field: value}}"""
    _, text = q.cmd("cat /proc/services")
    rows, head = {}, None
    for l in text.split("\n"):
        f = l.split()
        if f[:2] == ["NAME", "STATE"]:
            head = f
        elif head and len(f) == len(head):
            rows[f[0]] = dict(zip(head, f))
    return rows

def wait_state(q, name, state, timeout):
    end = time.time() + timeout
    while time.time() < end:
        row = table(q).get(name)
        if row and row["STATE"] == state:
            return row
        time.sleep(0.5)
    return table(q).get(name)

def write_file(q, path, *text):
    q.cmd("rm %s" % path)
    for l in text:
        q.cmd('echo "%s" >> %s' % (l, path))

def http_ok():
    try:
        with urllib.request.urlopen("http://127.0.0.1:%d/" % HTTP_PORT, timeout=5) as r:
            return r.status < 500
    except urllib.error.HTTPError as e:
        return e.code < 500
    except OSError:
        return False

def knock(port):
    """Open a connection to a forwarded port, wait a moment for what the guest does with it, close it."""
    try:
        with socket.create_connection(("127.0.0.1", port), timeout=5) as s:
            s.settimeout(1)
            return s.recv(64)
    except OSError:
        return b""

def count_lines(q, path):
    """How many lines the file has in the guest, 0 if it is not there"""
    _, text = q.cmd("wc %s" % path)
    m = re.search(r"^ *(\d+) +\d+ +\d+ +%s" % re.escape(path), text, re.M)
    return int(m.group(1)) if m else 0

def tasks_runtime(text, name):
    """RUNTIME_MS of the named task in the text of /proc/tasks (columns are found by the header)"""
    head = None
    for l in text.split("\n"):
        f = l.split()
        if "RUNTIME_MS" in f and "NAME" in f:
            head = f
        elif head and len(f) == len(head) and f[head.index("NAME")] == name:
            return int(f[head.index("RUNTIME_MS")])
    return None

def init_runtime(q):
    return tasks_runtime(q.cmd("cat /proc/tasks")[1], "init")

def lost_exits(q, rounds=10):
    """Start six programs that end at once in one pass of init, again and again. While init still starts the later
    ones, another core can collect the first and give its task number to the next. Returns what was not recorded."""
    q.cmd("mkdir /root/exits")
    for n in range(1, 7):
        write_file(q, "/root/exits/e%d.svc" % n, "exec = chello", "args = exit %d" % n, "start = boot", "restart = never")
    wrong = []
    for i in range(rounds):
        q.cmd("cp /root/exits/*.svc /etc/services.d")
        q.cmd("service reload")
        for n in range(1, 7):
            row = wait_state(q, "e%d" % n, "off", 15)
            if row.get("LAST_END") != "exit:%d" % n:
                wrong.append("round %d, e%d: %s %s" % (i + 1, n, row.get("STATE"), row.get("LAST_END")))
        q.cmd("rm /etc/services.d/e?.svc")
        q.cmd("service reload")
    return wrong

def main():
    os.chdir(ROOT)
    os.makedirs(OUT, exist_ok=True)
    made = None if IMAGE else subprocess.run(["nice", "make", "SOC=qemu-virt", "-j" + JOBS, "BUILD=" + BUILD, "TESTS=1"],
                                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if made and made.returncode:
        log(made.stdout[-3000:])
        abort("the build of %s failed" % BUILD)
    disk = os.path.join(OUT, "disk.img")
    with open(disk, "wb") as f:
        f.truncate(64 << 20)
    q = Qemu(disk)
    if not q.login(120):
        abort("first boot: no login prompt")
    time.sleep(3)

    # ---- what a fresh system runs ----
    t = table(q)
    system = ["console", "gui", "syslogd", "settingsd"]
    ok = all(n in t and t[n]["STATE"] == "running" and t[n]["OWNER"] == "system" and t[n]["BOOT"] == "on" for n in system)
    ok = ok and t.get("timesync", {}).get("STATE") in ("running", "waiting") and "ntpd" not in t and "crond" not in t
    ok = ok and t.get("httpd", {}).get("STATE") == "disabled" and t["httpd"]["BOOT"] == "off" and not http_ok()
    ok = ok and t.get("sshd", {}).get("STATE") == "disabled" and t["sshd"]["BOOT"] == "off" and not knock(HTTP_PORT + 2)
    case("boot", "the system services run after a first boot", ok,
         ["%s %s pid %s" % (n, r["STATE"], r["PID"]) for n, r in t.items()])
    rc, text = q.cmd("service")
    case("list", "service lists them with the old columns first",
         rc == 0 and "NAME            STATE      PID  AT BOOT" in text and re.search(r"console +running +\d+ +on", text) is not None,
         lines(text, "NAME", "console"))
    rc, text = q.cmd("service status console")
    case("status", "service status shows state, pid and definition",
         rc == 0 and re.search(r"console: running, pid \d+, up \d+ s", text) is not None and "command: getty" in text
         and "restart always" in text, lines(text, "console:", "owner", "command"))
    rc, text = q.cmd("service status nosuch")
    case("noname", "an unknown name is an error", rc != 0 and "no service named nosuch" in text, lines(text, "service:"))

    # ---- a service that ends every time (checked at the end: it needs four minutes) ----
    q.cmd("mkdir /etc/services.d")
    write_file(q, "/etc/services.d/crasher.svc", "exec = true", "start = boot", "restart = always")
    crash_from = len(q.buf)
    q.cmd("service reload")
    crash_t0 = time.time()

    # ---- the SSH server: off until enabled, then started by the first connection, which it answers ----
    q.cmd("service enable sshd")
    q.cmd("service start sshd")
    banner = knock(HTTP_PORT + 2)
    row = table(q)["sshd"]
    case("demand-sshd", "the first connection starts sshd, which takes the port over and answers it",
         banner.startswith(b"SSH-2.0-") and row["STATE"] == "running" and row["RESTARTS"] == "0",
         ["banner: %r" % banner, "sshd: %s" % row])

    # ---- the web server: off until enabled, then started by the first request ----
    q.cmd("service enable httpd")
    q.cmd("service start httpd")
    waiting = table(q)["httpd"]
    answered = False
    for _ in range(5):          # the first answer can take a while on a busy host
        answered = answered or http_ok()
        time.sleep(2)
    running = table(q)["httpd"]
    case("demand-httpd", "httpd has no task until a request arrives, and answers that request",
         waiting["STATE"] == "waiting" and waiting["PID"] == "-" and answered and running["STATE"] == "running",
         ["before: %s" % waiting, "after: %s" % running])
    q.cmd("service stop httpd")
    off = wait_state(q, "httpd", "off", 15)       # "stopping" may take up to 5 s before it is off or failed
    closed = not http_ok()
    q.cmd("service start httpd")
    on = table(q)["httpd"]
    case("stopstart", "stop ends a service and closes its port, start lets it wait again",
         off["STATE"] == "off" and off["LAST_END"] == "stopped" and closed and on["STATE"] == "waiting" and http_ok(),
         ["stopped: %s, port closed: %s; started: %s" % (off["STATE"], closed, on["STATE"])])

    # ---- a listening service comes back after restarts ----
    again = []
    for _ in range(6):
        q.cmd("service restart httpd")
        time.sleep(2)
        again.append(http_ok())
    case("listen", "httpd answers after six restarts (its listening socket is not leaked)", all(again),
         ["after each restart: %s" % again])

    # ---- restarts in quick succession: never two instances ----
    rounds = []
    for _ in range(3):
        for _ in range(5):
            q.cmd("service restart httpd")
        time.sleep(2)
        ok = http_ok()
        row = wait_state(q, "httpd", "running", 15)
        _, text = q.cmd("cat /proc/tasks")
        listeners = [l.strip() for l in text.split("\n") if l.split() and "httpd" in l.split() and "cat" not in l]
        rounds.append((row["STATE"], len(listeners), ok))
    case("rapid", "five restarts without a pause leave exactly one httpd, and it answers (three rounds)",
         all(r == ("running", 1, True) for r in rounds), ["state, httpd tasks, answers: %s" % rounds])

    # ---- a killed service is started again after one second ----
    write_file(q, "/etc/services.d/victim.svc", "exec = sleep", "args = 1000", "start = boot")
    q.cmd("service reload")
    start = len(q.buf)
    pid = table(q)["victim"]["PID"]
    q.cmd("kill %s" % pid)
    row = wait_state(q, "victim", "running", 6)
    text = q.since(start)
    case("kill", "a killed service is restarted after a 1 s delay",
         row["STATE"] == "running" and row["PID"] != "-" and row["RESTARTS"] == "1" and row["LAST_END"] == "ended"
         and "[init] victim ended, restart in 1 s" in text, lines(text, "[init]") + ["now: %s" % row])

    # ---- bad files ----
    start = len(q.buf)
    write_file(q, "/etc/services.d/bad.svc", "exec = true", "colour = blue")
    write_file(q, "/etc/services.d/loop-a.svc", "exec = sleep", "args = 1000", "start = boot", "after = loop-b")
    write_file(q, "/etc/services.d/loop-b.svc", "exec = sleep", "args = 1000", "start = boot", "after = loop-a")
    write_file(q, "/etc/services.d/orphan.svc", "exec = sleep", "args = 1000", "start = boot", "after = nothing")
    write_file(q, "/etc/services.d/sshd.svc", "exec = sleep", "args = 1000", "start = boot")
    write_file(q, "/etc/services.d/open.svc", "exec = sleep", "args = 1000", "start = boot")
    q.cmd("chmod 666 /etc/services.d/open.svc")
    write_file(q, "/etc/services.d/essential.svc", "exec = sleep", "args = 1000", "essential = yes")
    write_file(q, "/etc/services.d/first.svc", "exec = sleep", "args = 1000", "start = boot")
    write_file(q, "/etc/services.d/second.svc", "exec = sleep", "args = 1000", "start = boot", "after = first")
    write_file(q, "/etc/services.d/later.svc", "exec = sleep", "args = 1000", "start = login")
    q.cmd("service reload")
    time.sleep(1)
    t = table(q)
    text = q.since(start)
    rc, st = q.cmd("service status bad")
    rc2, st2 = q.cmd("service start bad")
    case("badfile", "an unknown key makes the file invalid and the service failed",
         t.get("bad", {}).get("STATE") == "failed" and "bad file, line 2" in st and rc2 != 0 and "bad file, line 2" in st2,
         lines(st + st2, "bad"))
    case("cycle", "a dependency cycle leaves its services failed",
         t.get("loop-a", {}).get("STATE") == "failed" and t.get("loop-b", {}).get("STATE") == "failed"
         and "dependency cycle" in text, lines(text, "cycle"))
    case("missing", "a missing requirement leaves the service failed",
         t.get("orphan", {}).get("STATE") == "failed" and "requirement nothing missing" in text, lines(text, "orphan"))
    case("builtin", "a file cannot redefine a system service",
         t["sshd"]["OWNER"] == "system" and "sshd: a service with this name exists" in text,
         lines(text, "sshd"))
    case("perms", "a file that others can write is ignored", "open" not in t and "open.svc ignored" in text, lines(text, "open.svc"))
    case("essential", "essential is refused in a file on disk", t.get("essential", {}).get("STATE") == "failed",
         ["essential: %s" % t.get("essential")])
    case("order", "after: the requirement is started first",
         t.get("first", {}).get("STATE") == "running" and t.get("second", {}).get("STATE") == "running"
         and int(t["first"]["PID"]) != int(t["second"]["PID"]) and t["second"]["OWNER"] == "admin",
         ["first pid %s, second pid %s" % (t.get("first", {}).get("PID"), t.get("second", {}).get("PID"))])
    case("later", "a start mode of a later stage is accepted but not started",
         t.get("later", {}).get("STATE") == "failed", ["later: %s" % t.get("later")])

    # ---- reload drops a service whose file is gone, and repairs one whose file was fixed ----
    q.cmd("rm /etc/services.d/second.svc")
    write_file(q, "/etc/services.d/bad.svc", "exec = sleep", "args = 1000")
    q.cmd("service reload")
    end = time.time() + 6               # a removed service is listed as stopping until its task is gone
    while "second" in table(q) and time.time() < end:
        time.sleep(0.5)
    t = table(q)
    rc, _ = q.cmd("service start bad")
    case("reload", "reload removes a deleted service, keeps the apps of the image and accepts a repaired file",
         "second" not in t and t.get("settingsd", {}).get("STATE") == "running" and t["first"]["STATE"] == "running" and t["bad"]["STATE"] in ("off", "disabled") and rc == 0
         and table(q)["bad"]["STATE"] == "running", ["bad after repair: %s" % t["bad"]["STATE"]])

    # ---- start on demand: a service that waits, and one that crashes at every connection ----
    q.cmd("firewall allow from lan to 8081")          # a service of its own gets no port by itself
    write_file(q, "/etc/services.d/crash-d.svc", "exec = true", "start = demand", "listen = tcp:8081")
    q.cmd("firewall allow 8081/tcp")          # a service of /etc/services.d needs a rule (docs/network/firewall.md)
    q.cmd("service reload")
    time.sleep(1)
    waiting = table(q).get("crash-d", {})
    for _ in range(10):
        knock(HTTP_PORT + 1)
    after = table(q).get("crash-d", {})
    case("demand-wait", "a service on demand waits without a task, and a connection starts it",
         waiting.get("STATE") == "waiting" and waiting.get("PID") == "-" and int(after.get("RESTARTS", "0")) >= 1,
         ["before: %s" % waiting, "after ten connections: %s" % after])
    case("demand-backoff", "ten connections to a service that crashes do not start it more often than the delays allow",
         1 <= int(after.get("RESTARTS", "0")) <= 4, ["restarts: %s" % after.get("RESTARTS")])
    rc, _ = q.cmd("service stop crash-d")
    closed = table(q).get("crash-d", {})
    case("demand-stop", "stop closes the port of a waiting service",
         rc == 0 and closed.get("STATE") == "off", ["stopped: %s" % closed])

    # ---- timers ----
    write_file(q, "/etc/services.d/every.svc", "exec = echo", "args = tick >> /tmp/every.log", "start = timer",
               "timer = every 1m")
    write_file(q, "/etc/services.d/minute.svc", "exec = echo", "args = tick >> /tmp/minute.log", "start = timer",
               "timer = * * * * *")
    q.cmd('echo "* * * * * echo tick >> /tmp/cron.log" >> /etc/crontab')
    q.cmd('date -s "2026-12-18 11:04:40"')
    q.cmd("service reload")
    time.sleep(3)
    first = count_lines(q, "/tmp/every.log")
    time.sleep(65)
    second = count_lines(q, "/tmp/every.log")
    minute = count_lines(q, "/tmp/minute.log")
    cron = count_lines(q, "/tmp/cron.log")
    t = table(q)
    case("every", "an \"every\" timer runs at once and then by its period, and leaves no task",
         first == 1 and second == 2 and t["every"]["STATE"] == "waiting" and t["every"]["PID"] == "-",
         ["lines after 3 s: %d, after 68 s: %d; %s" % (first, second, t["every"])])
    case("cron-timer", "a timer with five fields runs when the minute comes", minute >= 1 and t["minute"]["STATE"] == "waiting",
         ["lines: %d" % minute])
    case("crontab", "the lines of /etc/crontab run without a crond task", cron >= 1, ["lines: %d" % cron])
    q.cmd("rm /etc/services.d/every.svc")
    q.cmd("rm /etc/services.d/minute.svc")
    q.cmd('echo "# none" > /etc/crontab')
    q.cmd("service reload")
    time.sleep(2)

    # ---- idle exit: the web server has had no request for more than its 60 s ----
    row = wait_state(q, "httpd", "waiting", 30)
    case("idle-exit", "a service on demand ends when idle, waits again, and the next request starts it",
         row["STATE"] == "waiting" and row["PID"] == "-" and row["LAST_END"] != "stopped" and http_ok(),
         ["idle: %s" % row])

    row = wait_state(q, "sshd", "waiting", 30)
    case("idle-sshd", "sshd ends when nobody is connected, and the next connection starts it again",
         row["STATE"] == "waiting" and row["PID"] == "-" and knock(HTTP_PORT + 2).startswith(b"SSH-2.0-"), ["idle: %s" % row])

    # ---- programs: each a process of its own ----
    q.cmd("useradd svcuser")
    def program(name, args, *more):
        write_file(q, "/etc/services.d/%s.svc" % name, "exec = chello", "args = %s" % args, *more)
    program("p-quiet", "linger 600000", "start = boot", "restart = never")
    q.cmd("service reload")
    time.sleep(6)
    # The line comes 2 s after the start, when no task starts or ends: only the write itself can wake init. The
    # file is read directly, because "service log" would write out what waits
    _, text = q.cmd("cat /var/log/services/p-quiet/p-quiet.log")
    case("log-quiet", "the only line of a service that then says nothing is in its log file within 4 s", "lingering" in text,
         lines(text, "lingering", "No such file"))
    program("p-env", "env HOME", "user = svcuser", "start = boot", "restart = never")
    program("p-ok", "exit 0", "start = boot", "restart = on-failure")
    program("p-fail", "exit 3", "start = boot", "restart = on-failure")
    program("p-ref", "exit 78", "start = boot", "restart = always")
    program("p-crash", "crash", "start = boot", "restart = never")
    program("p-sleep", "sleep 600000", "user = svcuser", "start = boot", "restart = always")
    program("p-hog", "hog", "start = boot", "restart = never", "mem_max = 8M")
    program("p-spew", "spew", "start = manual", "log_max = 4K")
    q.cmd("service reload")
    time.sleep(8)
    t = table(q)
    def row(name):
        return t.get(name, {})
    pid = row("p-sleep").get("PID", "-")
    _, procs = q.cmd("cat /proc/procs")
    mine = [l.split() for l in procs.split("\n") if l.split()[:1] == [pid]]
    case("program", "a definition that names a program runs it as a process of its own",
         row("p-sleep").get("STATE") == "running" and len(mine) == 1,
         ["p-sleep: %s" % row("p-sleep"), "PID RSS_KB ... of a small C program: %s" % mine])
    _, text = q.cmd("service log p-env")
    case("program-user", "it runs as the definition's user, in its home, with HOME set",
         re.search(r"HOME=/home/svcuser cwd=/home/svcuser uid=[1-9]\d*", text) is not None, lines(text, "HOME="))
    case("exit-ok", "exit status 0 with restart = on-failure is not started again",
         row("p-ok").get("STATE") == "off" and row("p-ok").get("LAST_END") == "exit:0" and row("p-ok").get("RESTARTS") == "0",
         ["p-ok: %s" % row("p-ok")])
    case("exit-fail", "a failing exit status is restarted with the delays",
         row("p-fail").get("LAST_END") == "exit:3" and 1 <= int(row("p-fail").get("RESTARTS", "0")) <= 4,
         ["p-fail: %s" % row("p-fail")])
    _, text = q.cmd("service status p-ref")
    case("exit-78", "exit status 78 leaves the service failed at once",
         row("p-ref").get("STATE") == "failed" and row("p-ref").get("RESTARTS") == "0" and "refused to start" in text,
         lines(text, "p-ref", "restarts"))
    case("fault", "a program that faults is reported as such", row("p-crash").get("LAST_END") == "fault",
         ["p-crash: %s" % row("p-crash")])
    _, text = q.cmd("service log p-hog")
    got = re.search(r"got (\d+) MB before the system said no", text)
    over = table(q).get("p-hog", {}).get("LAST_END") == "limit"      # or ended for it, both are the limit at work
    case("mem-max", "mem_max limits what a program can allocate", over or (got is not None and int(got.group(1)) < 8),
         lines(text, "got", "failed"))
    q.cmd("kill %s" % pid)
    time.sleep(3)
    row_killed = table(q).get("p-sleep", {})
    case("killed", "a killed program is recorded as killed and started again",
         row_killed.get("LAST_END") == "killed" and row_killed.get("STATE") == "running", ["p-sleep: %s" % row_killed])
    q.cmd("service stop p-sleep")
    stopped_row = wait_state(q, "p-sleep", "off", 10)
    _, procs = q.cmd("cat /proc/procs")
    case("program-stop", "stop ends the process",
         stopped_row["STATE"] == "off" and not any(l.split()[:1] == [row_killed.get("PID")] for l in procs.split("\n")),
         ["stopped: %s" % stopped_row])
    _, text = q.cmd("ls -l /var/log/services/p-env")
    case("log-owner", "the log of a service belongs to the user it runs as",
         re.search(r"svcuser +svcuser +\d+ +p-env\.log", text) is not None, lines(text, "p-env"))
    q.cmd("service start p-spew")
    time.sleep(4)
    q.cmd("service stop p-spew")
    _, text = q.cmd("ls -l /var/log/services/p-spew")
    sizes = {m.group(2): int(m.group(1)) for m in re.finditer(r"(\d+) +(p-spew\.log(?:\.0)?)\b", text)}
    case("log-cap", "a log is renamed at log_max and one older file is kept",
         set(sizes) == {"p-spew.log", "p-spew.log.0"} and max(sizes.values()) <= 8192, lines(text, "p-spew"))
    for name in ("p-env", "p-ok", "p-fail", "p-ref", "p-crash", "p-sleep", "p-hog", "p-spew"):
        q.cmd("rm /etc/services.d/%s.svc" % name)
    q.cmd("service reload")
    time.sleep(2)

    wrong = lost_exits(q)
    case("exit-each", "programs that end while init starts the next ones each keep their own exit status", not wrong, wrong)

    # ---- no polling ----
    # Init works once a minute (the crontab, the time zone), so one window may see that: a loop that polls
    # would show in every window.
    used = []
    for _ in range(3):
        a = init_runtime(q)
        time.sleep(8)
        b = init_runtime(q)
        used.append(None if a is None or b is None else b - a)
    case("idle", "init does nothing between its times: one of three 8 s windows costs it almost no CPU time",
         None not in used and min(used) <= 5, ["RUNTIME_MS of init per window: %s" % used])

    # ---- a job of the signed-in user ----
    q.cmd("useradd seat")
    nobody = table(q).get("trash-clean", {})
    rc_none, text_none = q.cmd("service start trash-clean")
    q.cmd("session login seat -n")
    time.sleep(3)
    armed = table(q).get("trash-clean", {})
    _, status = q.cmd("service status trash-clean")
    case("session-job", "trash-clean waits only while somebody is signed in",
         nobody.get("STATE") == "off" and rc_none != 0 and "no one is signed in" in text_none
         and armed.get("STATE") == "waiting" and "signed-in user" in status,
         ["signed out: %s" % nobody, "signed in: %s" % armed])
    if os.environ.get("SVC_TEST_SLOW"):
        log("       ... waiting five minutes for the first run of trash-clean")
        time.sleep(310)
        ran = table(q).get("trash-clean", {})
        case("session-run", "it first runs five minutes after the sign-in and ends with status 0",
             ran.get("LAST_END") == "exit:0" and ran.get("STATE") == "waiting", ["after: %s" % ran])
    else:
        rc, _ = q.cmd("service start trash-clean")
        time.sleep(3)
        ran = table(q).get("trash-clean", {})
        case("session-run", "started by hand it runs as that user, ends with status 0 and waits again",
             rc == 0 and ran.get("LAST_END") == "exit:0" and ran.get("STATE") == "waiting", ["after: %s" % ran])
    _, text = q.cmd("ls -l /var/log/services/trash-clean")
    case("session-log", "each user of a session job has a log directory that others cannot enter",
         re.search(r"drwxr-x--- +\d+ +seat +seat[^\n]* \d+", text) is not None, lines(text, "drwx"))
    q.cmd("session logout")
    gone_row = wait_state(q, "trash-clean", "off", 30)
    case("session-end", "a sign-out switches the job off", gone_row["STATE"] == "off", ["signed out: %s" % gone_row])

    # ---- a named zone: daylight saving comes from the table in the image ----
    q.cmd("echo Europe/Berlin > /etc/timezone")
    utc = []
    for when in ("2026-07-15 12:00:00", "2027-01-15 12:00:00"):
        q.cmd('date -s "%s"' % when)
        _, text = q.cmd("date -u")
        m = re.search(r" (\d\d):\d\d:\d\d UTC", text)
        utc.append(m.group(1) if m else None)
    case("zone-name", "a zone named in /etc/timezone applies its summer and winter time",
         utc == ["10", "11"], ["UTC hour of 12:00 local in July and January: %s" % utc])
    q.cmd("echo +00:00 > /etc/timezone")
    q.cmd('date -s "2026-12-18 12:00:00"')

    # ---- essential services are not stopped by hand ----
    rc, text = q.cmd("service stop console")
    rc2, text2 = q.cmd("service restart gui")
    t = table(q)
    case("essential-stop", "stop and restart are refused for an essential service",
         rc != 0 and rc2 != 0 and "console is an essential system task" in text and t["console"]["STATE"] == "running"
         and t["gui"]["RESTARTS"] == "0", lines(text + text2, "service:"))

    # ---- ten quick ends: failed ----
    wait = 250 - (time.time() - crash_t0)
    log("       ... waiting %d s for the service that keeps ending" % max(wait, 0))
    row = wait_state(q, "crasher", "failed", max(wait, 1) + 30)
    text = q.since(crash_from)
    delays = re.findall(r"\[init\] crasher ended, restart in (\d+) s", text)
    rc, st = q.cmd("service status crasher")
    case("failed", "a service that ends ten times in a row is left failed, with growing delays",
         row["STATE"] == "failed" and delays == ["1", "2", "4", "8", "16", "32", "60", "60", "60"]
         and "ended 10 times in a row" in st and "crasher is not started again" in text,
         ["delays: %s" % " ".join(delays)] + lines(st, "crasher:"))

    # ---- disable survives a reboot; an old inittab changes nothing ----
    q.cmd("service disable settingsd")
    q.cmd("service disable first")
    write_file(q, "/etc/inittab", "rc:sysinit:sh /etc/rc", "console:respawn:getty", "sshd:respawn:sshd",
               "httpd:respawn:httpd", "ntpd:respawn:ntpd", "crond:respawn:crond", "mine:respawn:sleep 1000")
    q.cmd("echo ntpd >> /etc/services.off")             # an old disk that had switched ntpd off
    q.cmd("echo 'echo rc-ran > /tmp/rc-ran' > /etc/rc")
    rc, text = q.cmd("cat /etc/services.off")
    q.pos = len(q.buf)
    boot_from = len(q.buf)
    q.send("reboot")
    if not q.login(120):
        abort("no login prompt after the reboot")
    time.sleep(3)
    t = table(q)
    boot = q.since(boot_from)
    rc, rcran = q.cmd("cat /tmp/rc-ran")
    case("disable", "service disable and enable hold across a reboot, for a system service too",
         t["settingsd"]["STATE"] == "disabled" and t["settingsd"]["BOOT"] == "off" and t["first"]["STATE"] == "disabled"
         and t["httpd"]["STATE"] == "waiting" and t["httpd"]["BOOT"] == "on",
         ["settingsd: %s, httpd: %s; state file: %s" % (t["settingsd"]["STATE"], t["httpd"]["STATE"],
                                                        " ".join(lines(text, "settingsd", "first", "httpd")))])
    names = [n for n in t if t[n]["STATE"] == "running"]
    case("oldname", "a disk that had ntpd switched off keeps time sync off",
         t.get("timesync", {}).get("STATE") == "disabled", ["timesync: %s" % t.get("timesync")])
    case("inittab", "an inittab of the old kind boots the same services, plus the line root added",
         all(n in names for n in ["console", "gui", "syslogd"]) and "ntpd" not in t and "crond" not in t
         and t.get("mine", {}).get("OWNER") == "admin"
         and t["mine"]["STATE"] == "running" and "rc-ran" in rcran and "is a system service" not in boot,
         ["running: %s" % " ".join(names)])
    q.cmd("service enable settingsd")
    rc, _ = q.cmd("service start settingsd")
    t = table(q)
    case("enable", "enable and start bring it back",
         rc == 0 and t["settingsd"]["STATE"] == "running" and t["settingsd"]["BOOT"] == "on")

    q.p.kill()
    q.p.wait()
    failed = [r for r in results if not r[2]]
    log("\n== %d cases, %d failed; console log: %s" % (len(results), len(failed), os.path.join(OUT, "console.log")))
    sys.exit(1 if failed else 0)

if __name__ == "__main__":
    main()
