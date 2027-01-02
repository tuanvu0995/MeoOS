#!/usr/bin/env python3
"""Login screen, lock screen and log out, tested in QEMU (docs/ui/login-lock.md).

    make BUILD=build-arm64
    python3 tools/session-test.py [--build build-arm64] [--port 52400] [--shots out/screenshots]

Boots the image headless with a fresh disk image of its own, drives the screen through QMP (keys, pointer)
and checks the result on the serial console. Uses two TCP ports on localhost: --port (serial) and the next
one (QMP). Needs qemu-system-aarch64. Exit status 0 when every check passed.
"""
import argparse, json, os, re, socket, subprocess, sys, tempfile, time

ap = argparse.ArgumentParser()
ap.add_argument("--build", default="build-arm64")
ap.add_argument("--port", type=int, default=52400)
ap.add_argument("--smp", type=int, default=int(os.environ.get("QEMU_SMP", "2")), help="CPU cores of the virtual machine")
ap.add_argument("--shots", default=None, help="folder for screenshots (default: a temporary folder)")
args = ap.parse_args()
WT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(WT, args.build)
SER, QMP = args.port, args.port + 1
OUT = os.path.abspath(args.shots) if args.shots else tempfile.mkdtemp(prefix="c3os-session-")
TMP = tempfile.mkdtemp(prefix="c3os-session-tmp-")

ANSI = re.compile(r"\x1b\[[0-9;]*[A-Za-z]")
KEYS = {' ': 'spc', '-': 'minus', '.': 'dot', '/': 'slash', '\n': 'ret'}

# The kernel prints an event line in pieces, and the shell's prompt can land between them on the console
CUT_BY_PROMPT = re.compile(r"(\[session\] event [^\r\n]*?)((?:root|guest|adam)@meoos:[^\r\n#$]*[#$] )([^\r\n]*\r?\n)")

def unmixed(text):
    """The console text with such a line whole again and the prompt after it."""
    return CUT_BY_PROMPT.sub(r"\1\3\2", text)

class VM:
    def __init__(self, disk, fresh=False, kernel=None):
        if fresh and os.path.exists(disk): os.remove(disk)
        if not os.path.exists(disk):
            with open(disk, "wb") as f: f.truncate(64 << 20)    # not dd: its size suffixes differ between systems
        self.p = subprocess.Popen(["qemu-system-aarch64", "-M", "virt,gic-version=2", "-cpu", "cortex-a57", "-m", "128M", "-smp", str(args.smp),
            "-kernel", kernel or f"{BUILD}/c3os.elf", "-device", "ramfb", "-device", "virtio-keyboard-device",
            "-device", "virtio-tablet-device", "-global", "virtio-mmio.force-legacy=false",
            "-drive", f"file={disk},if=none,format=raw,id=hd0", "-device", "virtio-blk-device,drive=hd0",
            "-device", "virtio-rng-device",       # entropy: without it passwd refuses to make a salt
            "-display", "none", "-S", "-serial", f"tcp:127.0.0.1:{SER},server,nowait", "-qmp", f"tcp:127.0.0.1:{QMP},server,nowait"])
        self.s = self.connect(SER); self.s.settimeout(0.2)
        self.q = self.connect(QMP); self.qf = self.q.makefile("rw")
        self.qf.readline(); self.qmp("qmp_capabilities")
        self.log = ""
        self.qmp("cont")
    def connect(self, port, timeout=60):
        """A connection to one of QEMU's ports as soon as it listens: a busy host may take seconds to start it."""
        end = time.time() + timeout
        while True:
            try: return socket.create_connection(("127.0.0.1", port))
            except OSError:
                if self.p.poll() is not None: raise RuntimeError(f"QEMU ended with status {self.p.returncode} before port {port} opened")
                if time.time() > end:
                    self.p.kill()
                    raise
                time.sleep(0.05)
    def qmp(self, cmd, **args):
        self.qf.write(json.dumps({"execute": cmd, "arguments": args}) + "\n"); self.qf.flush()
        while True:
            r = json.loads(self.qf.readline())
            if "return" in r or "error" in r: return r
    def read(self, t=0.3):
        end = time.time() + t; out = ""
        while time.time() < end:
            try:
                d = self.s.recv(65536).decode("latin1"); out += d
            except socket.timeout: pass
        out = ANSI.sub("", out)                            # ls colours its names
        self.log = unmixed(self.log + out); return out
    def expect(self, pat, timeout=30):
        end = time.time() + timeout; buf = ""
        while time.time() < end:
            buf = unmixed(buf + self.read(0.2))
            if re.search(pat, buf): return buf
        raise RuntimeError(f"timeout waiting for {pat!r}; got: {buf[-600:]!r}")
    def send(self, text): self.s.sendall(text.encode())
    def sh(self, line, timeout=30):
        self.read(0.1); self.send(line + "\n")
        out = self.expect(r"[#$] (\[(session|test)\][^\n]*\r?\n)*$", timeout)     # kernel log lines may follow the prompt
        return out
    def serial_login(self, user="root", password=None):
        self.send("\n"); self.expect("login: "); self.send(user + "\n")
        if password is not None: self.expect("Password: "); self.send(password + "\n")
        return self.expect(r"[#$] $|incorrect", 40)
    def key(self, *keys):
        self.qmp("send-key", keys=[{"type": "qcode", "data": k} for k in keys]); time.sleep(0.15)
    def type(self, text):
        for c in text:
            if c.isupper(): self.key("shift", c.lower())
            else: self.key(KEYS.get(c, c))
    def move(self, x, y, W=800, H=600):
        self.qmp("input-send-event", events=[{"type": "abs", "data": {"axis": "x", "value": int(x * 32767 / W)}},
                                              {"type": "abs", "data": {"axis": "y", "value": int(y * 32767 / H)}}]); time.sleep(0.15)
    def click(self, x, y):
        self.move(x, y)
        for d in (True, False):
            self.qmp("input-send-event", events=[{"type": "btn", "data": {"down": d, "button": "left"}}]); time.sleep(0.15)
    def shot(self, name):
        path = name if name.startswith("/") else os.path.abspath(name)
        time.sleep(0.4)
        r = self.qmp("screendump", filename=path, format="png"); assert "return" in r, r
        return path
    def frame(self, skip_rows=230):
        """Raw pixels of the screen below the clock (which changes every minute)."""
        path = f"{TMP}/frame.ppm"
        r = self.qmp("screendump", filename=path); assert "return" in r, r
        data = open(path, "rb").read()
        parts = data.split(b"\n", 3)                       # P6, "W H", maxval, pixels
        w = int(parts[1].split()[0])
        return parts[3][skip_rows * w * 3:]
    def stop(self):
        try: self.qmp("quit")
        except Exception: pass
        try: self.p.wait(5)
        except Exception: self.p.kill()

res = []
def check(name, ok, detail=""):
    res.append((name, ok)); print(("PASS " if ok else "FAIL ") + name, detail, flush=True)
def state(vm): return vm.sh("session").split("\n")[1].strip()
def until(fn, timeout=20):
    """Poll a condition: the guest may be slow when this computer is busy."""
    end = time.time() + timeout
    while not fn():
        if time.time() > end: return False
        time.sleep(0.5)
    return True
def is_state(vm, prefix): return until(lambda: state(vm).startswith(prefix))
def tasks(vm): return sorted(re.findall(r"\d+:\d+\.\d+ (\w+)", vm.sh("ps")))
def stat(vm, path):
    """(octal mode, type, owner name) of a path from the stat command, or None when it does not exist."""
    m = re.search(r"Type: ([^\r\n]+)\r?\nAccess: \((\d+)/\S+\)\s+Uid: \(\s*\d+/\s*(\w+)\)", vm.sh(f"stat {path}"))
    return (m.group(2), m.group(1).strip(), m.group(3)) if m else None
HOME = "/home/guest"
FOLDERS = [HOME + "/" + n for n in ("Documents", "Downloads", "Desktop", "Music", "Pictures", "Videos")]
PRIVATE = ("0700", "directory", "guest")
def reply(vm, line, timeout=30):
    """What a command printed, without the echoed command line and the next prompt."""
    return "\n".join(vm.sh(line, timeout).replace("\r", "").split("\n")[1:-1]).strip()
def passwd(vm, user, pw):
    vm.send(f"passwd {user}\n"); vm.expect("New password: "); vm.send(pw + "\n")
    vm.expect("Retype new password: "); vm.send(pw + "\n"); return vm.expect(r"updated successfully", 40) + vm.read(0.5)

DISK = f"{BUILD}/session-test-disk.img"
vm = VM(DISK, fresh=True)
try:
    vm.expect(r"\[gui\].*\n", 30)
    t0 = time.time(); out = vm.serial_login(); dt = time.time() - t0
    check("serial login as root without password", "root@meoos" in out, f"{dt:.1f}s")
    check("boot ends at the login screen", is_state(vm, "none"))
    check("no desktop app before sign-in", "desktop" not in tasks(vm))
    vm.sh('date -s "2026-12-24 09:41:00"'); vm.move(700, 300)
    vm.sh("settings set session.autostart counter")     # nothing is started by default: an app to watch
    time.sleep(1.2); vm.shot(f"{OUT}/first-start-light.png")
    # first start: no ordinary account yet, so the Setup Assistant takes the screen (docs/ui/login-lock.md, "First start").
    # Hello, Region, Time Zone, Keyboard, Network, then the account; errors one at a time, for the first wrong field
    def step(*keys):
        for k in keys: vm.key(k); time.sleep(0.6)
    def clear(n=16):
        for _ in range(n): vm.key("backspace")
    accounts = lambda: reply(vm, "cat /etc/passwd")
    step("ret"); vm.type("germany"); time.sleep(0.5); vm.shot(f"{OUT}/first-start-region-light.png")
    step("ret", "ret", "ret", "ret")                        # region, keyboard, network, the zone guessed from the region
    vm.shot(f"{OUT}/first-start-account-light.png")
    vm.type("Adam Smith"); vm.key("tab"); clear(); vm.type("9adam")
    vm.key("tab"); vm.type("four"); vm.key("tab"); vm.type("four"); step("ret")
    vm.shot(f"{OUT}/first-start-invalid-name-light.png")
    check("first start: a name that is not allowed creates nothing", "adam" not in accounts() and is_state(vm, "none"))
    clear(); vm.type("adam"); step("ret"); vm.shot(f"{OUT}/first-start-short-password-light.png")
    check("first start: a password under 6 characters creates nothing", "adam" not in accounts())
    clear(); vm.type("c3os-secret"); vm.key("tab"); clear(); vm.type("c3os-secreT"); step("ret")
    vm.shot(f"{OUT}/first-start-mismatch-light.png")
    check("first start: two different passwords create nothing", "adam" not in accounts())
    clear(); vm.type("c3os-secret"); vm.key("tab"); vm.type("my cat"); step("ret")
    vm.shot(f"{OUT}/first-start-computer-light.png")
    step("ret", "ret"); vm.shot(f"{OUT}/first-start-done-light.png")    # the computer's name, the look
    step("ret"); time.sleep(2)
    check("first start creates the account, an administrator, and signs it in",
          is_state(vm, "active, user adam") and reply(vm, "admin") == "root adam", f"{state(vm)} / {reply(vm, 'admin')}")
    check("... with the full name, the hint, the zone and the computer's name",
          ":Adam Smith:" in accounts() and "user.hint.adam=my cat" in reply(vm, "cat /etc/settings.conf")
          and "time.zone=Europe/" in reply(vm, "cat /etc/settings.conf") and reply(vm, "cat /etc/hostname") == "Adams-MeoOS",
          reply(vm, "cat /etc/settings.conf /etc/hostname"))
    vm.key("ctrl", "alt", "backspace"); check("... and logs out", is_state(vm, "none")); time.sleep(3)
    vm.shot(f"{TMP}/after-first.png")
    check("root is refused a desktop, also from the console", "not possible" in vm.sh("session login root -n") and is_state(vm, "none"))
    print(passwd(vm, "root", "c3os-secret")[-80:])
    print(vm.sh("useradd guest")[-120:]); print(passwd(vm, "guest", "guest-secret")[-80:])
    st = {p: stat(vm, p) for p in [HOME] + FOLDERS}
    check("useradd creates the home with its six folders", all(v and v[1] == "directory" for v in st.values()), str(st))
    check("they are private (0700) and belong to the user", all(v == PRIVATE for v in st.values()), str(st))
    vm.sh("echo keep > /home/guest/Documents/keep.txt"); vm.sh("chmod 755 /home/guest/Desktop"); vm.sh("rm -r /home/guest/Downloads")
    vm.sh("echo file > /home/guest/Downloads")          # a file where a folder should be
    # an account from before it had them: one folder is missing, and one is the user's own
    vm.sh("rm -r /home/guest/Videos")
    vm.sh("echo mine > /home/guest/Pictures/mine.txt"); vm.sh("chmod 755 /home/guest/Pictures")
    home_before = vm.sh("ls -la /home/guest /home/guest/Documents")
    vm.sh("session events &")
    vm.key("esc"); time.sleep(6)          # the screen re-reads the accounts when it is used (5 s cache)
    vm.key("esc"); time.sleep(1.5)
    vm.shot(f"{OUT}/login-light.png")

    # wrong password
    vm.type("wrong-pass"); vm.shot(f"{TMP}/typed.png"); vm.key("ret"); time.sleep(2.5)
    check("wrong password rejected (login)", is_state(vm, "none"))
    vm.shot(f"{OUT}/login-wrong-password-light.png")
    time.sleep(1.5)
    # correct password
    vm.type("c3os-secret"); vm.key("ret"); time.sleep(3)
    check("correct password accepted (login)", is_state(vm, "active, user adam"), state(vm))
    check("desktop and the autostart app start", {"desktop", "counter"} <= set(tasks(vm)))
    vm.shot(f"{OUT}/desktop-after-login-light.png")

    # open the Editor, type, then lock with Leader+L
    vm.sh("editor /root/lock.txt &"); time.sleep(1.5)
    vm.type("before"); vm.key("ctrl", "s"); time.sleep(0.8); vm.shot(f"{TMP}/editor-before.png")
    check("keys reach the focused app when unlocked", until(lambda: vm.key("ctrl", "s") or "before" in vm.sh("cat /root/lock.txt")))
    before = tasks(vm)
    vm.key("meta_l", "l"); time.sleep(1)
    check("Leader+L locks", is_state(vm, "locked, user adam"), state(vm))
    vm.move(700, 500)
    vm.shot(f"{OUT}/lock-light.png")
    # while locked: keys and clicks must not reach apps
    vm.key("esc"); vm.click(150, 14); vm.click(16, 14); vm.click(458, 300); vm.click(400, 300)
    vm.key("ctrl", "a"); vm.key("delete"); vm.key("esc")
    check("locked: no app started by clicks", until(lambda: tasks(vm) == before), str(tasks(vm)))
    vm.key("ctrl", "alt", "backspace"); time.sleep(2.5)
    check("locked: Ctrl+Alt+Backspace does not log out", is_state(vm, "locked") and until(lambda: tasks(vm) == before), state(vm))
    vm.type("nope"); vm.key("ret"); time.sleep(2.5)
    check("wrong password rejected (lock)", is_state(vm, "locked"))
    time.sleep(1.5); vm.key("esc")
    vm.type("c3os-secret"); vm.key("ret"); time.sleep(3)
    check("correct password unlocks", is_state(vm, "active"), state(vm))
    vm.key("ctrl", "s"); time.sleep(0.8)
    out = vm.sh("cat /root/lock.txt")
    check("locked: nothing typed reached the app", "before" in out and "nope" not in out and "secret" not in out, repr(out))
    vm.type("-after"); vm.key("ctrl", "s"); time.sleep(0.8); vm.shot(f"{TMP}/editor-after.png")
    check("keys reach the app again after unlock", until(lambda: vm.key("ctrl", "s") or "before-after" in vm.sh("cat /root/lock.txt")))

    # lock through the API (console command); a window opened while locked must stay invisible and deaf
    vm.sh("session lock"); check("session lock (API) locks", is_state(vm, "locked"))
    vm.sh("session login adam -n")
    check("locked: 'session login' does not unlock", is_state(vm, "locked, user adam"), state(vm))
    vm.move(700, 500); time.sleep(1.2); a = vm.frame()
    n = tasks(vm).count("editor")
    vm.sh("editor /root/hidden.txt &"); time.sleep(1.5); b = vm.frame()
    check("window opened while locked is created", until(lambda: tasks(vm).count("editor") == n + 1))
    check("locked: a new window changes no pixel below the clock", a == b)
    vm.type("zzz"); vm.key("ctrl", "s"); time.sleep(0.8); vm.key("esc")
    check("locked: keys do not reach the new window", "zzz" not in vm.sh("cat /root/hidden.txt"))
    vm.type("c3os-secret"); vm.key("ret"); time.sleep(3)
    check("unlock again", is_state(vm, "active"))
    vm.key("ctrl", "alt", "l"); time.sleep(0.5)
    check("Ctrl+Alt+L locks", is_state(vm, "locked"))
    # throttling: three wrong passwords, then the right one is refused during the delay
    for i in range(3): vm.type("bad"); vm.key("ret"); time.sleep(2.6)
    vm.shot(f"{OUT}/lock-retry-delay-light.png")
    vm.type("c3os-secret"); vm.key("ret"); time.sleep(0.6)
    check("attempt during the retry delay is ignored", is_state(vm, "locked"))
    time.sleep(5); vm.key("ret"); time.sleep(1)
    check("what was typed during the delay was not kept", is_state(vm, "locked"))
    vm.type("c3os-secret"); vm.key("ret"); time.sleep(3)
    check("accepted after the delay", is_state(vm, "active"), state(vm))

    # log out with Ctrl+Alt+Backspace
    vm.key("ctrl", "alt", "backspace"); time.sleep(3)
    check("Ctrl+Alt+Backspace logs out", is_state(vm, "none"))
    until(lambda: not {"counter", "editor"} & set(tasks(vm))); ts = tasks(vm)
    check("log out ends the user's apps", "counter" not in ts and "editor" not in ts, str(ts))
    check("serial shell survives log out", "sh" in ts)
    vm.shot(f"{TMP}/after-logout.png")

    # second user: pick with Down, sign in
    vm.key("down"); time.sleep(0.5); vm.shot(f"{OUT}/login-second-user-light.png")
    vm.type("guest-secret"); vm.key("ret"); time.sleep(3)
    check("second user signs in", is_state(vm, "active, user guest"), state(vm))
    home_after = vm.sh("ls -la /home/guest /home/guest/Documents")
    # (.appdata is made by the app sandbox and .desktop-positions by the desktop, both running as guest now:
    # neither is the sign-in's doing)
    check("sign-in changes nothing that exists in the home",
          "\n".join(l for l in home_after.split("\n") if ".appdata" not in l and ".desktop-positions" not in l
                    and not l.rstrip().endswith(" Videos")) == home_before, home_after)
    check("sign-in makes a folder that is missing, private and the user's", stat(vm, HOME + "/Videos") == PRIVATE, str(stat(vm, HOME + "/Videos")))
    own = stat(vm, HOME + "/Pictures")
    check("sign-in leaves a folder of the user's own as it is", own == ("0755", "directory", "guest")
          and "mine" in vm.sh("cat /home/guest/Pictures/mine.txt"), str(own))
    check("existing file kept", "keep" in vm.sh("cat /home/guest/Documents/keep.txt") and "file" in vm.sh("cat /home/guest/Downloads"))
    check("the incomplete home is logged, sign-in went on", "incomplete (mask 4)" in vm.sh("dmesg | grep home"))
    ps = vm.sh("ps"); m = re.search(r"\n\s*\d+\s+(\d+)\s.*counter", ps)
    check("their apps run as that user", bool(m) and m.group(1) == "1001", m.group(0).strip() if m else ps)
    vm.send("su guest\n"); vm.expect(r"\$ $"); r = vm.sh("session logout")
    check("the user may log out through the API", is_state(vm, "none"), r[-60:])
    r = vm.sh("session login adam -n")
    check("'session login' is refused for a caller who is not root", "not possible" in r and is_state(vm, "none"), r[-80:])
    vm.send("exit\n"); vm.expect(r"# $")
    time.sleep(2.5)
    uids = lambda: set(re.findall(r"\n\s*\d+\s+(\d+)\s", vm.sh("ps")))
    check("no task or process of that user is left after the log out", until(lambda: "1001" not in uids(), 8), str(uids()))

    # a deleted home comes back at the next sign-in
    vm.sh("rm -r /home/guest"); check("home deleted", stat(vm, HOME) is None)
    vm.sh("session login guest -n"); time.sleep(0.5)
    st = {p: stat(vm, p) for p in [HOME] + FOLDERS}
    check("sign-in recreates a deleted home with its folders, private and owned by the user", all(v == PRIVATE for v in st.values()), str(st))
    vm.sh("session logout"); time.sleep(2.5)
    # sign-in without a password from the serial root console, for scripts and tests
    vm.sh("session login adam -n"); time.sleep(0.5)
    check("session login adam -n", is_state(vm, "active, user adam") and "counter" not in tasks(vm))
    vm.sh("explorer &"); time.sleep(1)
    vm.sh("session logout"); time.sleep(3)
    check("session logout (API)", is_state(vm, "none") and "explorer" not in tasks(vm), str(tasks(vm)))

    # password change on the console: listeners get keys of the old and the new password
    vm.send("su guest\n"); vm.expect(r"\$ $"); vm.send("passwd\n")
    vm.expect("Current password: "); vm.send("guest-secret\n"); vm.expect("New password: "); vm.send("guest-second\n")
    vm.expect("Retype new password: "); vm.send("guest-second\n"); vm.expect(r"updated successfully", 40); vm.read(0.5)
    vm.send("exit\n"); vm.expect(r"# $")
    log = vm.sh("dmesg | grep session")
    ev = re.findall(r"\[session\] event (\w+) uid (\d+)(?: key tag (\w+)| no key)(?: old key tag (\w+))?", log)
    print("\n".join(map(str, ev)))
    kinds = [e[0] for e in ev]
    check("events in order", kinds == ["login","lock","unlock","lock","unlock","lock","unlock","logout","login","logout","login","logout","login","logout","password"], str(kinds))
    roots = {e[2] for e in ev[:7] if e[0] in ("login", "unlock")}
    check("login and unlock carry the same derived key", len(roots) == 1 and "" not in roots, str(roots))
    check("another user gets another key", ev[8][1] == "1001" and ev[8][2] not in roots and ev[8][2] != "")
    check("session login (no password typed) carries no key", ev[10][2] == "" and ev[12][2] == "")
    check("password event: old key = that user's login key, new key differs", ev[14][3] == ev[8][2] and ev[14][2] not in ("", ev[8][2]), str(ev[14]))

    # the retry delays cannot be reset by signing in to another account
    for i in range(3): vm.type("bad"); vm.key("ret"); time.sleep(2.6)            # root: 3 mistakes, 5 s delay
    time.sleep(5.5); vm.key("esc"); vm.key("down")
    vm.type("guest-second"); vm.key("ret"); time.sleep(3)
    check("another account signs in with its new password", is_state(vm, "active, user guest"), state(vm))
    vm.key("ctrl", "alt", "backspace"); time.sleep(3); vm.key("down")           # back to root
    vm.type("bad"); vm.key("ret"); time.sleep(2.6)                               # 4th mistake: 10 s, not 1 s
    vm.type("c3os-secret"); vm.key("ret"); time.sleep(1.5)
    check("mistakes at one account still count after another account signed in", is_state(vm, "none"), state(vm))
    time.sleep(10); vm.type("c3os-secret"); vm.key("ret"); time.sleep(3)
    check("accepted after the longer delay", is_state(vm, "active, user adam"), state(vm))
    vm.key("ctrl", "alt", "backspace"); time.sleep(3)

    # dark theme
    vm.sh("settings set ui.dark 1"); time.sleep(1.2)
    vm.key("esc"); vm.shot(f"{OUT}/login-dark.png")
    vm.type("c3os-secret"); vm.key("ret"); time.sleep(3)
    check("last user is preselected", is_state(vm, "active, user adam"), state(vm))
    vm.shot(f"{OUT}/desktop-after-login-dark.png")
    vm.key("meta_l", "l"); time.sleep(1); vm.type("abc"); vm.shot(f"{OUT}/lock-dark.png")
    check("locked (dark)", is_state(vm, "locked")); vm.key("esc"); vm.sh("settings set ui.dark 0"); time.sleep(1)

    # serial login still asks for the password now
    vm.send("exit\n"); out = vm.serial_login("root", "bad")
    check("serial: wrong password refused", "incorrect" in out)
    t0 = time.time(); out = vm.serial_login("root", "c3os-secret")
    check("serial: correct password accepted", "root@meoos" in out, f"{time.time()-t0:.1f}s")

    # uids are never reused (docs/ui/login-lock.md, "Accounts and uids"); adam has uid 1000, guest 1001
    def useradd(name):
        m = re.search(r"\(uid (\d+)\)", vm.sh(f"useradd {name}")); return int(m.group(1)) if m else None
    a = useradd("anna"); vm.sh("userdel anna"); b = useradd("ben")
    check("a new account does not get the uid of a deleted one", a == 1002 and b == 1003, f"{a} {b}")
    time.sleep(0.5); log = vm.sh("dmesg | grep user_removed")
    check("removing an account sends user_removed with uid, name and delete_secrets 0",
          "event user_removed uid 1002 name anna delete_secrets 0" in log, log[-200:])
    check("the counter file holds the next uid", vm.sh("cat /etc/nextuid").split("\n")[1].strip() == "1004")
    vm.sh("userdel ben"); time.sleep(0.5); vm.stop()
    # Restart with a test build that has a strong user_secrets_remove() (tools/session-test-hooks.c)
    r = subprocess.run(["nice", "make", "-C", WT, f"BUILD={args.build}-hooks", "EXTRA_SRCS=tools/session-test-hooks.c", "TESTS=1", "-j2",
                        "SOC_LDFLAGS=-Wl,--wrap=user_secrets_remove,--wrap=svc_session_start,--wrap=svc_session_end"], capture_output=True, text=True,
                       env={k: v for k, v in os.environ.items() if k != "SDKROOT"})      # Python's own SDK breaks host links
    check("test build with the secrets hook", r.returncode == 0, r.stderr[-300:] if r.returncode else "")
    vm = VM(DISK, kernel=f"{BUILD}-hooks/c3os.elf"); vm.expect(r"\[gui\].*\n", 30); vm.serial_login("root", "c3os-secret")
    vm.sh("session events &")

    # hooks for the service manager: once per session, not at lock or unlock
    SVC = r"\[test\] svc_session_(start|end) uid (\d+), state (\d), counter (running|not running)"
    vm.type("c3os-secret"); vm.key("ret"); ok = is_state(vm, "active, user adam")
    C = "sessiontest clip"
    c0 = reply(vm, f"{C} secret")
    vm.key("meta_l", "l"); ok = ok and is_state(vm, "locked"); c1 = reply(vm, f"{C} size"); c2 = reply(vm, f"{C} plain")
    vm.type("c3os-secret"); vm.key("ret"); ok = ok and is_state(vm, "active"); c3 = reply(vm, f"{C} size")
    vm.sh("session lock"); is_state(vm, "locked"); c4 = reply(vm, f"{C} size")
    vm.type("c3os-secret"); vm.key("ret"); ok = ok and is_state(vm, "active")
    vm.key("ctrl", "alt", "backspace"); ok = ok and is_state(vm, "none"); time.sleep(3); c5 = reply(vm, f"{C} size")
    check("lock wipes a secret clipboard item and keeps a plain one; log out wipes the clipboard",
          [c0, c1, c2, c3, c4, c5] == ["clip 6", "clip 0", "clip 5", "clip 5", "clip 5", "clip 0"], str([c0, c1, c2, c3, c4, c5]))
    calls = re.findall(SVC, vm.sh("dmesg | grep svc_session"))
    # a log out from the screen asks the apps first (docs/ui/lifecycle.md): the autostart app has closed by then
    check("svc_session_start after sign-in and svc_session_end at log out, once each, not at lock/unlock",
          ok and calls == [("start", "1000", "1", "not running"), ("end", "1000", "0", "not running")], str(calls))
    vm.sh("session login guest -n"); vm.sh("session logout"); time.sleep(3)
    calls = [c[:2] for c in re.findall(SVC, vm.sh("dmesg | grep svc_session"))]
    check("the same for 'session login' and 'session logout', with that user's uid",
          calls == [("start", "1000"), ("end", "1000"), ("start", "1001"), ("end", "1001")], str(calls))
    vm.sh("session login adam"); is_state(vm, "active, user adam"); time.sleep(2)     # with the autostart app
    vm.sh("session logout"); is_state(vm, "none"); time.sleep(3)
    last = re.findall(SVC, vm.sh("dmesg | grep svc_session"))[-1]
    check("'session logout' does not ask: svc_session_end runs before the apps are ended",
          (last[0], last[3]) == ("end", "running"), str(last))

    # session.autostart is a list of system apps, never a command line: what is not one is skipped, sign-in goes on
    vm.sh('settings set session.autostart "explorer /root,counter;ps,/x/counter,reboot"')
    vm.sh("session login adam"); ok = is_state(vm, "active, user adam"); time.sleep(2); ts = tasks(vm)
    skipped = len(re.findall(r"autostart: entry \d skipped", vm.sh("dmesg | grep autostart")))
    check("autostart: entries with an argument, a shell character, a path or the name of a shell command are not run",
          ok and "explorer" not in ts and "counter" not in ts and skipped == 4, f"{ts} skipped {skipped}")
    vm.sh("session logout"); is_state(vm, "none"); time.sleep(3)
    vm.sh('settings set session.autostart "nosuchapp,counter,explorer"')
    vm.sh("session login adam"); ok = is_state(vm, "active, user adam"); until(lambda: "counter" in tasks(vm), 8); ts = tasks(vm)
    check("autostart: the apps of a list are started, an unknown name among them is skipped", ok and "counter" in ts and "explorer" in ts, str(ts))
    vm.sh("session logout"); is_state(vm, "none"); time.sleep(3)
    # the Editor was called TextEdit: a setting written then still starts it
    vm.sh("settings set session.autostart textedit"); vm.sh("session login adam")
    ok = is_state(vm, "active, user adam")
    check("autostart: the Editor's old name starts the Editor", ok and until(lambda: "editor" in tasks(vm)), str(tasks(vm)))
    vm.sh("session logout"); is_state(vm, "none"); time.sleep(3); vm.sh("settings set session.autostart counter")

    # login items: <home>/.login-items names apps that are started again as "<name> --restore"; it is the user's
    # file, so only plain app names are run, after session.autostart, at a sign-in and never on an unlock
    vm.sh("useradd tester"); passwd(vm, "tester", "tester-secret"); vm.sh('settings set session.autostart ""')
    items = "/home/tester/.login-items"
    def signed_in(option=""):
        def logged(): return re.findall(r"login items: [^\r\n]*", vm.sh("dmesg | grep login"))
        before = len(logged()); vm.sh("session login tester" + option)
        ok = is_state(vm, "active, user tester"); time.sleep(2); return ok, tasks(vm), logged()[before:]
    def kill(name): [vm.sh(f"kill {p}") for p in re.findall(rf"(?m)^\s*(\d+) .*\d+:\d+\.\d+ {name}\b", vm.sh("ps"))]; time.sleep(1)
    def signed_out(): vm.sh("session logout"); is_state(vm, "none"); time.sleep(3)
    vm.sh(f'echo "explorer /root" > {items}'); vm.sh(f'echo "counter;ps" >> {items}'); vm.sh(f"echo reboot >> {items}")
    vm.sh(f"echo /x/counter >> {items}"); vm.sh(f"echo explorer >> {items}"); vm.sh(f"echo explorer >> {items}")
    vm.sh(f"chown tester {items}")
    ok, ts, log = signed_in(" -n")
    check("login items: a sign-in that starts no desktop starts none", ok and "explorer" not in ts, str(ts))
    signed_out(); ok, ts, log = signed_in()
    check("login items: a plain app name is started once; arguments, paths and shell commands are skipped",
          ok and ts.count("explorer") == 1 and "counter" not in ts and sum("skipped (not an app" in l for l in log) == 4, f"{ts} {log}")
    vm.sh("session lock"); kill("explorer"); locked = is_state(vm, "locked"); vm.type("tester-secret"); vm.key("ret"); is_state(vm, "active, user tester"); time.sleep(2)
    check("login items: an unlock starts nothing", locked and is_state(vm, "active, user tester") and "explorer" not in tasks(vm), f"{locked} {state(vm)} {tasks(vm)}")
    signed_out(); vm.sh('settings set session.autostart explorer'); ok, ts, log = signed_in()
    check("login items: what session.autostart started is not started again", ok and ts.count("explorer") == 1, str(ts))
    signed_out(); vm.sh('settings set session.autostart ""'); vm.sh(f"chown root {items}"); ok, ts, log = signed_in()
    check("login items: a file that is not the user's own is ignored", ok and "explorer" not in ts and any("file ignored" in l for l in log), f"{ts} {log}")
    signed_out(); vm.sh(f"chown tester {items}")
    apps = ["counter", "hellogui", "editor", "notes", "terminal", "prefs", "photos", "taskmgr", "explorer"]
    vm.sh(f"echo {apps[0]} > {items}")
    for name in apps[1:]: vm.sh(f"echo {name} >> {items}")
    ok, ts, log = signed_in()
    check("login items: at most 8 apps are started, the rest is skipped",
          ok and "explorer" not in ts and len(log) == 1 and "more than 8 entries" in log[0], f"{ts} {log}")
    signed_out(); vm.sh(f"echo > {items}")
    for _ in range(10): vm.sh(f"echo xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx >> {items}")
    ok, ts, log = signed_in()
    check("login items: a file that is too long is ignored", ok and "explorer" not in ts and any("file ignored" in l for l in log), f"{ts} {log}")
    signed_out(); vm.sh("userdel tester")
    # a data disk from before the Apps window was removed still names it: passed over without a word
    vm.sh("settings set session.autostart launcher"); before = len(re.findall("autostart: entry", vm.sh("dmesg | grep autostart")))
    vm.sh("session login adam"); ok = is_state(vm, "active, user adam"); time.sleep(2)
    check("autostart: the removed Apps window is not started and not complained about",
          ok and "launcher" not in tasks(vm) and len(re.findall("autostart: entry", vm.sh("dmesg | grep autostart"))) == before)
    vm.sh("session logout"); is_state(vm, "none"); time.sleep(3); vm.sh("settings set session.autostart counter")

    # session_verify: its own retry counter, which does not delay the screen
    vm.sh("session login adam -n"); vm.sh("session logout"); is_state(vm, "none"); time.sleep(3)    # adam is preselected
    rs = []
    for i in range(3): rs.append(reply(vm, "sessiontest verify adam bad")); time.sleep(1.5 if i < 2 else 0)
    r = reply(vm, "sessiontest verify adam c3os-secret")
    m = re.fullmatch(r"verify -2 wait (\d+)", r)
    check("session_verify: three wrong passwords, then even the right one has to wait",
          all(x.startswith("verify -1") for x in rs) and bool(m) and 1 <= int(m.group(1)) <= 5, f"{rs} {r}")
    vm.type("c3os-secret"); vm.key("ret")
    check("the login screen is not delayed by failed session_verify calls", until(lambda: state(vm).startswith("active, user adam"), 4), state(vm))
    time.sleep(5)
    check("session_verify accepts the right password after the delay", reply(vm, "sessiontest verify adam c3os-secret") == "verify 0 wait 0")
    # the system calls, from a process: state with the lock count, lock, verify; no way to ask about another account
    C = "sessioncall"
    m0 = re.match(r"state 1 locks (\d+)", reply(vm, f"{C} state")); r = reply(vm, f"{C} lock")
    time.sleep(0.5); m1 = re.match(r"state 2 locks (\d+)", reply(vm, f"{C} state"))
    check("a process reads the state and the lock count, and may lock (system app)",
          bool(m0 and m1) and r.startswith("lock 0") and int(m1.group(1)) == int(m0.group(1)) + 1 and is_state(vm, "locked"), f"{m0} {r} {m1}")
    vm.type("c3os-secret"); vm.key("ret"); is_state(vm, "active")
    check("a system app running as root checks a password through the system call", reply(vm, f"{C} verify adam c3os-secret") == "verify 0 wait 0")
    check("bad pointers and a password that is too long are refused", reply(vm, f"{C} bad") == "bad 1 1 1")
    vm.send("su guest\n"); vm.expect(r"\$ $")
    r1 = reply(vm, f"{C} verify adam c3os-secret"); r2 = reply(vm, f"{C} verify guest guest-second")
    check("... running as a user it may ask about its own account only", r1 == "verify -1 wait 0" and r2 == "verify 0 wait 0", f"{r1} / {r2}")
    vm.send("exit\n"); vm.expect(r"# $")

    # the wait belongs to the account, whoever asks: wrong attempts through session_verify make passwd wait too
    for i in range(3): reply(vm, "sessiontest verify guest bad"); time.sleep(1.5 if i < 2 else 0)
    check("wrong attempts at one account do not delay another account", reply(vm, "sessiontest verify adam c3os-secret") == "verify 0 wait 0")
    vm.send("su guest\n"); vm.expect(r"\$ $"); vm.send("passwd\n"); vm.expect("Current password: "); vm.send("guest-second\n")
    r = vm.expect(r"try again in \d+ s|New password: |Authentication failure", 40)
    check("asking through another caller does not avoid the wait (passwd after session_verify)", "try again in" in r, r[-80:])
    if "New password" in r: vm.send("\x03")
    vm.read(0.5); vm.send("exit\n"); vm.expect(r"# $"); time.sleep(5)
    check("after the wait the right password is accepted and the count starts again", reply(vm, "sessiontest verify guest guest-second") == "verify 0 wait 0")

    # an account without a password: the screen lets it in, session_verify() never does, and no key is handed over
    n = useradd("nopw")
    vm.sh("grep -v nopw /etc/shadow > /tmp/shadow"); vm.sh("echo nopw: >> /tmp/shadow"); vm.sh("cp /tmp/shadow /etc/shadow"); vm.sh("rm /tmp/shadow")
    r1 = reply(vm, 'sessiontest verify nopw ""'); time.sleep(1.5); r2 = reply(vm, "sessiontest verify nopw anything")
    check("session_verify refuses an account without a password, whatever is supplied", r1.startswith("verify -1") and r2.startswith("verify -1"), f"{r1} / {r2}")
    vm.sh("settings set session.last_user nopw"); vm.sh("session logout"); is_state(vm, "none"); time.sleep(3)
    vm.key("ret")
    check("the same account signs in at the screen", is_state(vm, "active, user nopw"), state(vm))
    time.sleep(0.5); ev = re.findall(r"event login uid (\d+)( no key| key tag)", vm.sh("dmesg | grep 'event login'"))
    check("its sign-in hands no key to listeners", bool(ev) and ev[-1] == (str(n), " no key"), str(ev[-3:]))
    vm.sh("session logout"); is_state(vm, "none"); time.sleep(3)
    vm.send("su nopw\n"); vm.expect(r"\$ $")
    r1 = reply(vm, 'sessioncall passwd nopw anything nopw-secret'); r2 = reply(vm, 'sessioncall passwd nopw "" nopw-secret')
    check("own-password call: an account without a password takes an empty old one, nothing else",
          r1.startswith("passwd -1") and "passwd 0 wait 0" in r2, f"{r1} / {r2}")     # a kernel line may come first
    vm.send("exit\n"); vm.expect(r"# $"); vm.sh("userdel nopw")

    # changing one's own password from a process: the old one is needed, nobody else's can be changed
    time.sleep(1.5)
    check("own-password call: root cannot change another account's", reply(vm, f"{C} passwd guest guest-second guest-third") == "passwd -3 wait 0")
    vm.send("su guest\n"); vm.expect(r"\$ $")
    r = reply(vm, f"{C} passwd root c3os-secret changed-root")
    check("... a user cannot change another account's, even knowing its password", r == "passwd -3 wait 0", r)
    r = reply(vm, f"{C} passwd guest wrong-old guest-third")
    check("... a wrong old password is refused and starts the shared wait", r.startswith("passwd -1 wait "), r)
    time.sleep(1.5)
    r = reply(vm, f"{C} passwd guest guest-second short")
    check("... a new password under the minimum is refused", r == "passwd -4 wait 0", r)
    r = reply(vm, f"{C} passwd guest guest-second guest-third")
    check("... a standard user changes their own", r.startswith("passwd 0 wait 0") and reply(vm, f"{C} verify guest guest-third") == "verify 0 wait 0", r)
    r = reply(vm, f"{C} passwd guest guest-third guest-second")
    check("... and changes it back", r.startswith("passwd 0 wait 0"), r)      # an event line may follow
    vm.send("exit\n"); vm.expect(r"# $")
    # administrators and their consent: kernel checks, the shell prompt, the dialog
    time.sleep(1.5)
    vm.send("su guest\n"); vm.expect(r"\$ $")
    def asked(cmd, admin, pw):
        """A shell command that asks for an administrator: answer and return what it printed."""
        vm.send(cmd + "\n"); vm.expect("Administrator: "); vm.send(admin + "\n"); vm.expect("password: "); vm.send(pw + "\n")
        return vm.expect(r"\$ $", 40)
    r = asked("useradd zed", "adam", "wrong-one")
    check("a standard user needs an administrator to add a user: a wrong password adds nothing",
          "Authentication failure" in r and "no such user" in reply(vm, "id zed"), r[-80:])
    time.sleep(1.5); r = asked("admin add guest", "guest", "guest-second")
    check("... and cannot approve as themselves", "Authentication failure" in r and "guest" not in reply(vm, "admin"), r[-80:])
    time.sleep(1.5); r = asked("useradd zed", "adam", "c3os-secret")
    check("... with an administrator's password it is done", "Created user zed" in r, r[-120:])
    r = reply(vm, "passwd root"); check("nobody but root changes root's password", "may not change" in r, r)
    vm.send("exit\n"); vm.expect(r"# $")
    r = reply(vm, "admin add zed"); check("an account without a password cannot be an administrator", "must have a password" in r and reply(vm, "admin") == "root adam", r)
    passwd(vm, "zed", "zed-secret"); vm.sh("admin add zed")
    check("root makes an account with a password an administrator", reply(vm, "admin") == "root adam zed")
    r = reply(vm, "passwd -d zed") if False else reply(vm, "userdel zed")
    check("an administrator can be removed while another one stays", "Removed user zed" in r and reply(vm, "admin") == "root adam", r)
    r = reply(vm, "userdel adam"); check("the last administrator stays while there are other accounts", "only administrator" in r, r)
    r = reply(vm, "admin remove adam"); check("... and keeps the role", "only administrator" in r and reply(vm, "admin") == "root adam", r)

    # the same from a desktop process: the display server's dialog
    vm.sh("session login guest -n"); time.sleep(0.5)
    def ask(cmd): vm.read(0.2); vm.send(cmd + "\n"); time.sleep(1.5)
    def answer(): return re.search(r"admin [^\r\n]*", vm.expect(r"admin \d[^\r\n]*\r?\n", 30)).group(0).strip()
    ask(f"{C} adduser yuri &"); vm.shot(f"{TMP}/dialog-empty.png")
    vm.type("guest"); vm.key("tab"); vm.type("guest-second"); vm.shot(f"{OUT}/admin-dialog-light.png"); vm.key("ret"); time.sleep(2.5)
    vm.shot(f"{OUT}/admin-dialog-wrong-password-light.png")
    check("the dialog refuses an account that is not an administrator, and stays", "no such user" in reply(vm, "id yuri"))
    vm.key("tab"); [vm.key("backspace") for _ in range(8)]; vm.type("adam"); vm.key("tab"); time.sleep(1.5)
    vm.type("c3os-secret"); vm.key("ret"); r = answer()
    check("a process: refused before the consent, done once after it, refused again", r == "admin 0 add 1 0 1", r)
    ask(f"{C} ask user-delete yuri &"); vm.key("esc"); r = answer(); check("Escape cancels the dialog", r == "admin 1", r)
    ask(f"{C} ask user-delete yuri &"); vm.send("session lock\n"); r = answer(); check("a lock closes the dialog", r == "admin 1", r)
    vm.type("guest-second"); vm.key("ret"); time.sleep(3)
    # installing an update names the image by its whole digest; nothing is cut
    digest = "sha256:" + "0123456789abcdef" * 4; other = digest[:-1] + "0"
    r = reply(vm, f"sessiontest grant update-install {digest} adam c3os-secret {other}")
    check("an update consent holds the whole digest: another image gets nothing, the named one once", r == "grant 0 use 0 1 0", r)
    for bad in (digest[:-1], digest + "0", digest.upper().replace("SHA", "sha"), "sha256:" + "g" * 64):
        r = reply(vm, f"sessiontest grant update-install {bad} adam c3os-secret {bad}")
        check(f"... a target of {len(bad)} bytes that is not a digest is refused", r == "grant -3 use 0 0 0", r)
    ask(f"{C} ask update-install {digest} &"); vm.shot(f"{OUT}/admin-dialog-update-light.png"); vm.key("esc"); r = answer()
    check("a program may ask for an update install", r == "admin 1", r)
    for action in ("codecs-install", "codecs-remove"):
        ask(f"{C} ask {action} Media-codecs &"); vm.key("esc"); r = answer()
        check(f"the dialog words {action}", r == "admin 1", r)
    for action in ("pkg-install", "pkg-remove"):
        ask(f'{C} ask {action} "{digest} Media codecs" &'); vm.shot(f"{OUT}/admin-dialog-{action}.png"); vm.key("esc"); r = answer()
        check(f"the dialog words {action}", r == "admin 1", r)
        r = reply(vm, f"{C} ask {action} Media-codecs"); check(f"... {action} without a digest is refused", r == "admin 2", r)
    r = reply(vm, f"{C} ask make-coffee yuri"); check("an action the system cannot word is refused", r == "admin 2", r)
    vm.sh("session logout"); is_state(vm, "none"); time.sleep(3)
    r = reply(vm, f"{C} ask user-delete yuri"); check("... and so is any request with nobody signed in", r == "admin 2", r)
    vm.sh("userdel yuri"); vm.sh("userdel second") if False else None

    # one password length limit everywhere (USER_PASSWORD_MAX): what can be set can be typed at every login
    cdef = re.search(r"#define USER_PASSWORD_MAX (\d+)", open(f"{WT}/include/users.h").read())
    rdef = re.search(r"pub const USER_PASSWORD_MAX: usize = (\d+);", open(f"{WT}/sdk/rust/meokit/src/sys.rs").read())
    check("USER_PASSWORD_MAX is the same in C and in Rust", bool(cdef and rdef) and cdef.group(1) == rdef.group(1), f"{cdef and cdef.group(1)} {rdef and rdef.group(1)}")
    PMAX = int(cdef.group(1)); longest = ("abcdefghij" * 30)[:PMAX]
    lp = useradd("longpw")
    vm.send("passwd longpw\n"); vm.expect("New password: "); vm.send(longest + "x\n"); vm.expect("Retype new password: "); vm.send(longest + "x\n")
    r = vm.expect(r"passwd: [^\n]*\n", 40); vm.read(0.5)
    check("a password one byte over the limit is refused when it is set", "too long" in r and "locked" in reply(vm, "sessiontest state longpw"), r[-70:])
    r = passwd(vm, "longpw", longest)
    check("a password of exactly the limit can be set", "updated successfully" in r, r[-60:])
    check("... and passes session_verify", reply(vm, f"sessiontest verify longpw {longest}") == "verify 0 wait 0")
    check("... and one byte more does not", reply(vm, f"sessiontest verify longpw {longest}x").startswith("verify -1"))
    time.sleep(1.5)
    vm.sh("session login adam -n"); vm.sh("settings set session.last_user longpw"); vm.sh("session logout"); is_state(vm, "none"); time.sleep(3)
    vm.type(longest); vm.key("ret")
    check("... and signs in at the login screen", is_state(vm, "active, user longpw"), state(vm))
    vm.sh("session logout"); is_state(vm, "none"); time.sleep(3)
    vm.send("exit\n"); out = vm.serial_login("longpw", longest)
    check("... and logs in on the serial console", "longpw@meoos" in out, out[-60:])
    vm.send("exit\n"); vm.serial_login("root", "c3os-secret")

    # two tasks change the account files at the same time: no account lost, no uid twice, every file still parses
    names = [f"r{c}{i}" for i in range(4) for c in "ab"]
    for i in range(4):
        vm.sh(f"useradd ra{i} > /tmp/ra & useradd rb{i} > /tmp/rb & sessiontest setpw guest guest-second > /tmp/rs &"); time.sleep(3); vm.read(0.3)
    until(lambda: all(f"uid=" in reply(vm, f"id {x}") for x in names[-2:]), 90); time.sleep(1)
    ids = [re.search(r"uid=(\d+)", reply(vm, f"id {x}")) for x in names]
    passwd_lines = [l for l in reply(vm, "cat /etc/passwd").split("\n") if l.strip()]
    shadow_lines = [l for l in reply(vm, "cat /etc/shadow").split("\n") if l.strip()]
    check("accounts added by two tasks at once are all there, each with a uid of its own",
          all(ids) and len({m.group(1) for m in ids if m}) == len(names), str([m and m.group(1) for m in ids]))
    check("the account files are whole: one line per account, every line with all its fields",
          all(l.count(":") == 6 for l in passwd_lines) and all(sum(l.startswith(x + ":") for l in passwd_lines) == 1 for x in names)
          and all(sum(l.startswith(x + ":") for l in shadow_lines) == 1 for x in names + ["root", "guest", "adam"]), f"{len(passwd_lines)} {len(shadow_lines)}")
    check("a password set while accounts were added is the one that works", reply(vm, "sessiontest verify guest guest-second") == "verify 0 wait 0")
    for name in names: vm.sh(f"userdel {name}")

    c = useradd("cleo")
    check("still not reused after a restart", c == lp + 1 + len(names) and lp == n + 3, str(c))      # zed and yuri came in between
    vm.sh("rm /etc/nextuid"); d = useradd("dora")
    check("missing counter file: the next uid is above every account", d == c + 1, str(d))
    vm.sh("echo 12x > /etc/nextuid"); vm.sh("userdel dora"); e = useradd("emil")
    check("corrupt counter file: deleting the highest account still does not free its uid", e == c + 2, str(e))
    vm.sh("echo 1002 > /etc/nextuid"); f = useradd("finn")
    check("a counter that is too low never wins over the accounts", f == c + 3, str(f))

    # deleting the user's secrets is opt-in, and happens once, after the account is gone
    g = useradd("hana"); vm.sh("userdel hana"); time.sleep(0.5)
    check("userdel without the flag does not call user_secrets_remove", "user_secrets_remove" not in vm.sh("dmesg | grep test"))
    h = useradd("ivan"); vm.sh("userdel --delete-secrets ivan"); time.sleep(0.5)
    calls = re.findall(r"\[test\] user_secrets_remove uid (\d+), account (\w+)", vm.sh("dmesg | grep test"))
    check("userdel --delete-secrets calls it once, with that uid, after the account is gone", calls == [(str(h), "gone")] and h == g + 1, str(calls))
    log = vm.sh("dmesg | grep user_removed")
    check("user_removed carries delete_secrets 0 and 1", f"uid {g} name hana delete_secrets 0" in log and f"uid {h} name ivan delete_secrets 1" in log, log[-200:])
    vm.sh("echo 65534 > /etc/nextuid"); out = vm.sh("useradd gus")
    check("no uid left: useradd fails cleanly", "Created" not in out and "useradd:" in out and "no such user" in vm.sh("id gus"), out[-80:])

    # restart from a program: the user at the unlocked screen, not another user, not a locked screen
    C = "sessioncall"
    vm.sh("session login adam -n"); time.sleep(0.5)
    vm.send("su guest\n"); vm.expect(r"\$ $")
    r = reply(vm, f"{C} reboot"); check("a user who is not at the screen cannot restart", r.startswith("power -"), r)
    vm.send("exit\n"); vm.expect(r"# $")
    vm.sh("session lock"); vm.send("su adam\n"); vm.expect(r"\$ $")
    r = reply(vm, f"{C} reboot"); check("nor can a program while the screen is locked", r.startswith("power -"), r)
    vm.send("exit\n"); vm.expect(r"# $"); time.sleep(0.5)
    vm.type("c3os-secret"); vm.key("ret"); is_state(vm, "active")
    vm.send("su adam\n"); vm.expect(r"\$ $"); vm.send(f"{C} reboot\n")
    out = vm.expect(r"login: ", 90)
    check("the user at the screen restarts the machine without a password", "[power] restarting" in out, out[-200:])
    vm.stop()

    # a disk on which root already has a password: making the first account on the screen asks for it
    disk2 = f"{BUILD}/session-test-disk2.img"
    vm = VM(disk2, fresh=True); vm.expect(r"\[gui\].*\n", 30); vm.serial_login()
    passwd(vm, "root", "root-secret"); vm.move(700, 300); time.sleep(4)
    def create(root_pw):
        vm.type(root_pw); vm.key("ret")                   # the root password is the first field on such a disk
        vm.type("adam"); vm.key("ret"); vm.type("c3os-secret"); vm.key("ret"); vm.type("c3os-secret"); vm.key("ret")
        time.sleep(3)
    vm.shot(f"{OUT}/first-start-root-password-light.png")
    create("wrong-one")
    check("first start on an owned disk: a wrong root password creates nothing",
          "adam" not in reply(vm, "cat /etc/passwd") and is_state(vm, "none"))
    time.sleep(1.5); vm.sh("session logout")
    for _ in range(4): vm.key("esc"); vm.key("tab")    # empty every field; the focus is back on the first
    create("root-secret")
    check("... the right one creates the administrator and signs it in",
          is_state(vm, "active, user adam") and reply(vm, "admin") == "root adam", f"{state(vm)} / {reply(vm, 'admin')}")

    # ---- full name, last login, automatic login ----
    log = lambda: reply(vm, "cat /etc/lastlog")
    first = re.search(r"adam:(\d+)", log())
    check("a sign-in at the screen is recorded", bool(first), log())
    time.sleep(2); vm.sh("session lock"); is_state(vm, "locked"); vm.type("c3os-secret"); vm.key("ret"); is_state(vm, "active")
    check("an unlock is not", bool(first) and first.group(0) in log(), log())

    # ---- a ringing alarm on the lock screen: its buttons take the pointer only, every key goes to the password ----
    def as_adam(cmd):
        vm.send("su adam\n"); vm.expect(r"\$ $"); r = reply(vm, cmd); vm.send("exit\n"); vm.expect(r"# $"); return r
    vm.sh("session lock"); is_state(vm, "locked"); vm.move(700, 500)
    as_adam("alarm alert 1 10 lk Alarm")
    check("an alarm rings while locked", until(lambda: "ringing" in as_adam("alarm")), as_adam("alarm"))
    time.sleep(2); vm.type("c3os"); vm.shot(f"{TMP}/lock-alarm.png"); vm.click(362, 262); time.sleep(1.5)
    r = as_adam("alarm"); check("Snooze on the lock screen snoozes it", "snoozed" in r and is_state(vm, "locked"), r)
    as_adam("alarm alert 1 0 lk2 Alarm"); until(lambda: "ringing" in as_adam("alarm")); time.sleep(2)
    vm.click(400, 262); time.sleep(1.5)
    r = as_adam("alarm"); check("Stop ends it, the screen stays locked", "lk2" not in r and is_state(vm, "locked"), r)
    vm.type("-secret"); vm.key("ret")
    check("what was typed around the presses unlocks: the buttons took no key", is_state(vm, "active, user adam"), state(vm))
    as_adam("alarm cancel lk")
    vm.stop()
    vm = VM(disk2, kernel=f"{BUILD}-hooks/c3os.elf"); vm.expect(r"\[gui\].*\n", 30); vm.serial_login("root", "root-secret")
    check("after a restart nobody is signed in while automatic login is off", is_state(vm, "none"))
    vm.sh("useradd ben"); passwd(vm, "ben", "ben-secret")
    vm.send("su ben\n"); vm.expect(r"\$ $")
    r = reply(vm, "sessioncall fullname ben Benny"); check("one's own full name needs nobody's consent", r == "fullname 0" and ":Benny:/home/ben:" in reply(vm, "cat /etc/passwd"), r)
    r = reply(vm, "sessioncall fullname ben a:b"); check("... a name with a ':' is refused", r == "fullname -1" and ":Benny:" in reply(vm, "cat /etc/passwd"), r)
    r = reply(vm, "sessioncall fullname adam Mallory"); check("another account's full name needs consent", r == "fullname -1" and "Mallory" not in reply(vm, "cat /etc/passwd"), r)
    r = reply(vm, "sessioncall picture ben 1"); check("one's own picture needs nobody's consent", r == "picture 0" and reply(vm, "cat /etc/avatars") == "ben:1", r)
    r = reply(vm, "sessioncall picture ben 12"); check("... a number that is no picture is refused", r == "picture -1", r)
    r = reply(vm, "sessioncall picture adam 2"); check("another account's picture needs consent", r == "picture -1" and "adam" not in reply(vm, "cat /etc/avatars"), r)
    r = reply(vm, "echo ben:5 > /etc/avatars"); check("... and an app cannot write the file behind it", reply(vm, "cat /etc/avatars") == "ben:1", r)
    r = reply(vm, "sessioncall picture ben 11"); check("one's own image cannot be chosen before there is one", r == "picture -1", r)
    r = reply(vm, "sessioncall image ben"); check("one's own image is stored without consent; a bad pointer is refused", r == "image 0 -1", r)
    r = stat(vm, "/etc/avatar.ben"); size = reply(vm, "stat /etc/avatar.ben")
    check("it is kept as root's file of 48x48 pixels, and is the account's picture",
          bool(r) and r[2] == "root" and "9216" in size and "ben:11" in reply(vm, "cat /etc/avatars"), f"{r} {size}")
    r = reply(vm, "sessioncall image adam"); check("another account's image needs consent", r.startswith("image -1") and not stat(vm, "/etc/avatar.adam"), r)
    r = reply(vm, "sessioncall autologin ben 1"); check("automatic login, even one's own, needs consent", r == "autologin -1" and not reply(vm, "cat /etc/autologin 2>/dev/null").startswith("ben"), r)
    r = reply(vm, "echo ben > /etc/autologin"); check("... and an app cannot write the file behind it", "ben" != reply(vm, "cat /etc/autologin 2>/dev/null"), r)
    vm.send("exit\n"); vm.expect(r"# $")
    r = reply(vm, "sessiontest autologin root 1"); check("root is never signed in automatically", r != "autologin 0", r)
    r = reply(vm, "sessiontest autologin ben 1"); check("root's shell turns it on", r == "autologin 0" and reply(vm, "cat /etc/autologin") == "ben", r)
    vm.sh("session events &"); vm.stop()
    vm = VM(disk2, kernel=f"{BUILD}-hooks/c3os.elf"); vm.expect(r"\[gui\].*\n", 30); vm.serial_login("root", "root-secret")
    check("the chosen account is signed in at boot", is_state(vm, "active, user ben"), state(vm))
    vm.sh("session lock"); is_state(vm, "locked"); vm.key("ret"); time.sleep(1.5)
    check("... and locking still needs its password", is_state(vm, "locked"))
    vm.type("ben-secret"); vm.key("ret"); is_state(vm, "active")
    vm.sh("session logout"); is_state(vm, "none"); time.sleep(5)
    check("after a log out the login screen stays", is_state(vm, "none"))
    vm.sh("userdel ben")
    check("removing the account clears the setting, its record and its picture",
          reply(vm, "cat /etc/autologin") == "" and "ben:" not in log() and "ben:" not in reply(vm, "cat /etc/avatars") and not stat(vm, "/etc/avatar.ben"), log())

    # a lock just after a frame, so that the lock screen's own frame has to wait for the frame rate
    vm.sh("session login adam -n"); is_state(vm, "active, user adam"); time.sleep(2)
    magenta = lambda: b"\xff\x00\xff" * 64 in vm.frame(0)
    vm.read(0.2); vm.send("sessiontest lockframe &\n"); time.sleep(1.5); shown = magenta()
    time.sleep(3.5)
    check("a lock just after a frame draws the lock screen at once", shown and is_state(vm, "locked") and not magenta(),
          f"window shown before: {shown}")
    time.sleep(6); vm.type("c3os-secret"); vm.key("ret"); is_state(vm, "active, user adam")
    # the idle lock is made by the display server itself, in the middle of its turn: here while frames follow
    # each other
    vm.sh("sessiontest idleunit 2000"); vm.sh("settings set session.idle_lock_min 3")
    vm.key("shift"); vm.read(0.2); vm.send("sessiontest lockidle &\n"); time.sleep(1.5); shown = magenta()
    locked = until(lambda: state(vm).startswith("locked"), 20); time.sleep(1.5)
    check("the idle lock draws the lock screen while a window draws", shown and locked and not magenta(),
          f"window shown before: {shown}")
    time.sleep(5); vm.type("c3os-secret"); vm.key("ret"); is_state(vm, "active, user adam")
    vm.sh("settings set session.idle_lock_min 0"); vm.sh("session logout"); is_state(vm, "none"); time.sleep(5)

    # ---- the idle lock; the test build makes a "minute" of it 2 s, so 3 minutes are 6 s ----
    vm.sh("session login adam -n"); is_state(vm, "active, user adam")
    vm.sh("sessiontest idleunit 2000"); vm.sh("settings set session.idle_lock_min 3")
    check("an idle session locks by itself", until(lambda: state(vm).startswith("locked"), 20), state(vm))
    vm.type("c3os-secret"); vm.key("ret")
    check("... and is unlocked as usual", is_state(vm, "active, user adam"), state(vm))
    for _ in range(6): time.sleep(2); vm.key("shift")
    check("a person's input holds the idle lock off", is_state(vm, "active"), state(vm))
    vm.send("su adam\n"); vm.expect(r"\$ $")
    vm.send("sessioncall inhibit 14 &\n"); r = vm.expect(r"inhibit -?\d+ -?\d+\r?\n")    # printed after the prompt
    vm.send("exit\n"); vm.expect(r"# $")
    check("a system app holds it off for its own window, not for another id", "inhibit 0 -1" in r, r)
    time.sleep(9)
    check("held off while that window is there", is_state(vm, "active"), state(vm))
    check("locks once the program has ended", until(lambda: state(vm).startswith("locked"), 30), state(vm))
    vm.type("c3os-secret"); vm.key("ret"); is_state(vm, "active")
    vm.sh("settings set session.idle_lock_min 0"); time.sleep(9)
    check("0 is never", is_state(vm, "active"), state(vm))
finally:
    vm.stop()
bad = [n for n, ok in res if not ok]
print(f"\n{len(res) - len(bad)}/{len(res)} passed", "FAILED: " + ", ".join(bad) if bad else "")
print("screenshots:", OUT)
sys.exit(1 if bad else 0)
