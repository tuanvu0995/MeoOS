#!/usr/bin/env python3
"""Install onto an NVMe disk in QEMU (docs/system/installer-design.md).

    tools/install-test.py <stick build dir> <system.upd>

    stick build:   make SOC=qemu-pc BUILD=<a> DISK_INTERNAL_GRANT=1 DISK_INTERNAL_ROOT=1 \\
                       EXTRA_SRCS=tools/install-test-hooks.c
    system image:  make SOC=qemu-pc BUILD=<b> DISK_INTERNAL_ROOT=1 <b>/system.upd

QEMU q35 with OVMF starts from a USB disk of the boot stick's layout that holds the stick build's kernel and the
signed image. Two NVMe disks: one with another Linux loader and data, one Windows starts from. The installer app
runs the installation, driven by keyboard: the stick signs in as the live guest by itself, the installer chooses
the first disk, the Administrator window takes only the end of the serial (no password on the live stick) and Y
is pressed on the emulated USB keyboard. Checked: what both disks hold is named
and neither is refused for it, the stick itself is refused, nothing is written before Y, the Windows disk stays
byte-identical, the chosen disk ends up as a MeoOS disk that the firmware starts from slot A. Before that the
question is answered with Y for a disk whose partition table changed after it was asked, and nothing may be
written. After it the disk, with a file of the owner's on it, is
installed onto again and the machine is stopped while the data volume is made: no start may find the old file.
The installed disk's first start goes through the Setup Assistant to an administrator's desktop. Last, the Windows
disk is chosen too: it is warned about, never refused, and installed onto.
OVMF_CODE and OVMF_VARS name the firmware. KEEP_INSTALLED=<file> keeps a copy of the installed disk."""
import hashlib, json, os, select, shutil, socket, subprocess, sys, tempfile, time
import hostsdk  # noqa: F401  (SDKROOT on macOS)

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
BUILD, IMAGE = sys.argv[1], sys.argv[2]
OUT = os.path.join(BUILD, "install-test")
failures = []


def check(ok, what):
    print(("PASS " if ok else "FAIL ") + what, flush=True)
    if not ok:
        failures.append(what)


def digest(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 22), b""):
            h.update(block)
    return h.hexdigest()


def keep_sparse(source, copy):
    with open(source, "rb") as src, open(copy, "wb") as dst:
        dst.truncate(os.fstat(src.fileno()).st_size)
        at = 0
        while block := src.read(1 << 20):
            if block.count(0) != len(block):
                dst.seek(at)
                dst.write(block)
            at += len(block)


class Machine:
    def __init__(self, name, drives):
        variables, qmp = os.path.join(OUT, name + ".vars"), os.path.join(OUT, "qmp.sock")
        shutil.copy(os.environ["OVMF_VARS"], variables)
        if os.path.exists(qmp):
            os.unlink(qmp)
        args = ["qemu-system-x86_64", "-M", "q35", "-cpu", "max", "-smp", "4", "-m", "4G",
                "-drive", f"if=pflash,format=raw,readonly=on,file={os.environ['OVMF_CODE']}",
                "-drive", f"if=pflash,format=raw,file={variables}",
                "-vga", "std", "-nic", "none", "-display", "none", "-serial", "stdio",
                "-qmp", f"unix:{qmp},server=on,wait=off",
                "-device", "qemu-xhci,id=xhci", "-device", "usb-kbd,bus=xhci.0", *drives]
        self.name, self.log, self.pos = name, b"", 0
        self.q = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        for _ in range(300):
            if os.path.exists(qmp):
                break
            time.sleep(0.1)
        time.sleep(0.5)
        self.sock = socket.socket(socket.AF_UNIX)
        self.sock.connect(qmp)
        self.qmp_file = self.sock.makefile("rw")
        self.qmp_file.readline()
        self.qmp("qmp_capabilities")

    def qmp(self, command, **args):
        self.qmp_file.write(json.dumps({"execute": command, "arguments": args}) + "\n")
        self.qmp_file.flush()
        while True:
            reply = self.qmp_file.readline()
            if not reply or '"return"' in reply or '"error"' in reply:
                return reply

    def expect(self, text, timeout=600):
        end = time.time() + timeout
        while True:
            at = self.log.find(text.encode(), self.pos)
            if at >= 0:
                self.pos = at + len(text)
                return True
            if time.time() > end or self.q.poll() is not None:
                return False
            if select.select([self.q.stdout], [], [], 0.2)[0]:
                self.log += os.read(self.q.stdout.fileno(), 65536)

    def line(self, text):
        for c in (text + "\n").encode():
            self.q.stdin.write(bytes([c]))
            self.q.stdin.flush()
            time.sleep(0.01)

    def key(self, name):
        self.qmp("send-key", keys=[{"type": "qcode", "data": name}])

    def type(self, text):
        """Type lower-case letters and digits, with "\t" and "\n", on the emulated keyboard."""
        for c in text:
            self.key({"\t": "tab", "\n": "ret", " ": "spc"}.get(c, c))
            time.sleep(0.15)

    def screenshot(self, what):
        self.qmp("screendump", filename=os.path.join(OUT, f"{self.name}-{what}.ppm"))

    def stop(self):
        self.q.kill()
        self.q.wait()
        with open(os.path.join(OUT, self.name + ".console"), "wb") as f:
            f.write(self.log)


def nvme(i, image, serial):
    return ["-drive", f"if=none,id=n{i},format=raw,file={image}",
            "-device", f"nvme,drive=n{i},serial={serial}"]


def session(m):
    """The stick starts as a live system: the guest's desktop comes up by itself, with no account to make. Then a
    root shell on the console."""
    check(m.expect("login: "), "the system starts from the USB disk")
    m.line("root")
    check(m.expect("# "), "a shell")
    time.sleep(15)
    at = len(m.log)
    m.line("session; echo asked-$((40+2))")
    m.expect("asked-42", 60)
    check("active, user guest" in m.log[at:].decode("latin1"), "the live stick signs in as the guest by itself")
    at = len(m.log)
    m.line("admin; grep guest /etc/passwd; echo asked-$((40+2))")
    m.expect("asked-42", 60)
    said = m.log[at:].decode("latin1")
    check("root guest" in said and "guest:x:1000:" in said, "the guest is an administrator with uid 1000")


def first_start(m):
    """The first start of the installed disk: the Setup Assistant's steps, by keyboard, then the account's desktop."""
    check(m.expect("login: "), "the installed system starts")
    m.line("root")
    check(m.expect("# "), "a shell")
    time.sleep(15)
    m.screenshot("setup-hello")
    keys(m, "ret")                                      # Hello
    m.type("germany")
    keys(m, "ret", "ret", "ret")                        # Region, Keyboard, Network
    keys(m, "ret")                                      # the time zone the region suggests
    m.type("tester\t\tpassword1\tpassword1\tpets")      # the account's name follows the full name
    m.screenshot("setup-account")
    keys(m, "ret")                                      # Account
    keys(m, "ret", "ret")                               # Computer name, Look
    m.screenshot("setup-done")
    keys(m, "ret")                                      # Done
    time.sleep(8)
    at = len(m.log)
    m.line("session; admin; cat /etc/hostname; echo asked-$((40+2))")
    m.expect("asked-42", 60)
    said = m.log[at:].decode("latin1")
    check("active, user tester" in said and "root tester" in said, "the Setup Assistant makes an administrator and signs it in")
    check("guest" not in said, "no guest on the installed system")
    m.screenshot("desktop")


def keys(m, *names):
    for k in names:
        m.key(k)
        time.sleep(2)


def offered(m):
    """Is the installer a program here, to a shell logged in as root? Then quick search is asked for it, for the eye:
    <machine>-search.ppm."""
    at = len(m.log)
    m.line("which installer; echo which-$((40+2))")
    m.expect("which-42", 60)
    found = "/system/apps/installer" in m.log[at:].decode("latin1")
    m.qmp("send-key", keys=[{"type": "qcode", "data": k} for k in ("ctrl", "alt", "spc")])
    time.sleep(8)
    m.type("install")
    time.sleep(5)
    m.screenshot("search")
    time.sleep(1)
    m.key("esc")
    time.sleep(3)
    return found


def ask_to_install(m, serial="0001", tabs=2, downs=1):
    """The installer's screens by keyboard, up to the question at the machine for the first disk."""
    m.line("installer &")
    time.sleep(15)
    keys(m, "ret")                                      # Introduction: Enter is Continue
    keys(m, "ret")                                      # License: Enter is Agree
    time.sleep(8)
    keys(m, *["down"] * downs, "ret")                   # choose: the first disk, Enter continues
    time.sleep(8)
    # the warning page: no control is focused, and Enter leaves it and asks for nothing
    shown = window(m, "warning")
    keys(m, "ret")
    time.sleep(5)
    left = window(m, "left")
    keys(m, "ret")                                      # the choice again: Enter continues
    time.sleep(8)
    check(left != shown and window(m, "warning-again") == shown, "Enter on the warning page goes back")
    keys(m, *["tab"] * tabs, "spc")                     # to Erase and install (after Keep My Files on a MeoOS disk)
    time.sleep(8)
    m.screenshot("password")
    m.type(f"{serial}\n")                                # live: no password, only the end of the serial
    check(question_shown(m), "the question is asked at the machine")


def question_shown(m, timeout=180):
    """Waits for the question at the machine. Before it asks, the kernel loads the whole system image, and only then
    takes down what the disk holds: a change made to the disk earlier is part of what is asked about. On the screen:
    the desktop behind is dimmed and the question, wider than the Administrator window, is lit beside it."""
    end = time.time() + timeout
    while time.time() < end:
        m.screenshot("question")
        with open(os.path.join(OUT, m.name + "-question.ppm"), "rb") as f:
            _, size, _, pixels = f.read().split(b"\n", 3)
        width, height = map(int, size.split())
        light = lambda x, y: sum(pixels[3 * (y * width + x):][:3])
        # the size is the one the loader sets: the monitor's, so both places are told from the screen's
        if light(300, 150) < 500 and light(width // 2 + 200, height // 2) > 650:
            return True
        time.sleep(1)
    return False


def window(m, what):
    """The installer's window as it is on the screen: the rows below the desktop's top bar and above the dock."""
    m.screenshot(what)
    time.sleep(1)
    with open(os.path.join(OUT, f"{m.name}-{what}.ppm"), "rb") as f:
        _, size, _, pixels = f.read().split(b"\n", 3)
    row = 3 * int(size.split()[0])
    return pixels[200 * row:560 * row]


def press_y(m, text, timeout=15):
    """Y at the machine; a key counts once the question is on the screen."""
    for _ in range(4):
        m.key("y")
        if m.expect(text, timeout):
            return True
    return False


def changed(stick, data, windows):
    """The disk's partition table changes while the question is on the screen: Y writes nothing. A disk that is
    removed or swapped is covered by tests/host/diskseen_test.c: an NVMe device of this machine cannot be
    unplugged without the guest's help."""
    m = Machine("changed", stick + nvme(0, data, "DATADISK0001") + nvme(1, windows, "WINDISK00002"))
    try:
        session(m)
        ask_to_install(m)
        with open(data, "r+b") as f:                    # another table under the same identity
            f.seek(512 + 56)                            # the disk's GUID in the primary GPT header
            guid = f.read(16)
            f.seek(512 + 56)
            f.write(bytes([0x55] * 16))
        left = digest(data)
        refused = press_y(m, "[disks] installing failed", 60)
        time.sleep(5)
        m.screenshot("changed")
        check(refused and digest(data) == left, "a disk changed after the question is not written")
        with open(data, "r+b") as f:
            f.seek(512 + 56)
            f.write(guid)
    finally:
        m.stop()


def cut_off(stick, data, windows):
    """Installed onto again and stopped while the data volume is made: the old file is found by no start."""
    m = Machine("cut", stick + nvme(0, data, "DATADISK0001") + nvme(1, windows, "WINDISK00002"))
    try:
        session(m)
        ask_to_install(m, tabs=3)
        check(press_y(m, "[disks] installing: clearing"), "the second installation starts")
        check(m.expect("[disks] installing: data volume", 900), "and reaches the data volume")
    finally:
        m.stop()                                        # the power cut
    m = Machine("after-cut", nvme(0, data, "DATADISK0001"))
    try:
        if m.expect("login: ", 600):
            m.line("root")
            m.expect("# ")
            m.line("cat /root/keep; echo read-$((40+2))")
            m.expect("read-42", 60)
        time.sleep(3)
        check("kept-42" not in m.log.decode("latin1"), "the old data is not found after a cut-off reinstallation")
    finally:
        m.stop()


def main():
    os.makedirs(OUT, exist_ok=True)
    host = tempfile.mkdtemp()
    tool = os.path.join(host, "mktestdisks")
    subprocess.run(["cc", "-O1", "-I" + os.path.join(ROOT, "tests/host/stubs/ab"), "-I" + os.path.join(ROOT, "include"), "-I" + os.path.join(ROOT, "sdk/include"), "-I" + os.path.join(ROOT, "senfs/include"),
                    "-I" + os.path.join(ROOT, "senfs/src"), "-I" + os.path.join(ROOT, "soc/qemu-pc"), "-I" + os.path.join(ROOT, "sdk/third_party/monocypher"),
                    os.path.join(HERE, "mktestdisks.c"),
                    *(os.path.join(ROOT, f) for f in ("lib/installwrite.c", "lib/espfs.c", "lib/gpt.c", "sdk/lib/utf8.c", "lib/ab.c", "sdk/lib/sha256.c")),
                    *(os.path.join(ROOT, "sdk/third_party/monocypher", f) for f in ("monocypher.c", "monocypher-ed25519.c")),
                    *sorted(os.path.join(ROOT, "senfs/src", f) for f in os.listdir(os.path.join(ROOT, "senfs/src")) if f.endswith(".c")),
                    "-o", tool], check=True)
    system, data, windows = (os.path.join(OUT, n + ".img") for n in ("system", "data", "windows"))
    subprocess.run([tool, "stick", os.path.join(BUILD, "c3os.bin"), IMAGE, system], check=True)
    subprocess.run([tool, "data", data], check=True)
    subprocess.run([tool, "windows", windows], check=True)
    shutil.rmtree(host)
    stick = ["-drive", f"if=none,id=stick,format=raw,file={system}",
             "-device", "usb-storage,bus=xhci.0,drive=stick,bootindex=0"]
    stick[1] += ",snapshot=on"                          # every start of the stick is its first
    before = [digest(data), digest(windows)]

    changed(stick, data, windows)
    m = Machine("install", stick + nvme(0, data, "DATADISK0001") + nvme(1, windows, "WINDISK00002"))
    try:
        session(m)
        m.screenshot("desktop")                         # the question is asked over an unlocked desktop
        check(offered(m), "started from the stick, the installer is offered")

        at = len(m.log)
        m.line("lsdisk; echo listed-$((40+2))")
        m.expect("listed-42", 60)
        listed = m.log[at:].decode("latin1")

        def number(serial):                             # the disk's number in the list
            for l in listed.splitlines():
                if l.startswith("disk") and l.rstrip().endswith("serial ..." + serial):
                    return l[4:].split(":")[0]
            return None

        d, w = number("0001"), number("0002")
        check(d is not None and w is not None, f"both disks are listed ({d}, {w})")

        def asked(disk):                                # what installtest says of a disk
            at = len(m.log)
            m.line(f"installtest {disk}")
            m.expect("install-check: end")
            return m.log[at:].decode("latin1")

        said = asked(w)
        check("refused 0 " in said and "first: Windows" in said, "the Windows disk can be chosen; Windows is named")
        said = asked(d)
        check("refused 0 " in said and "FEDORA" in said.upper(), "the data disk can be chosen; its loader is named")
        # ---- the installer's screens, by keyboard; the consent dialog and the question are the real ones ----
        ask_to_install(m)
        check(digest(data) == before[0], "nothing is written before Y")
        check(press_y(m, "[disks] MeoOS is installed") or m.expect("[disks] MeoOS is installed", 900),
              "Y starts the installation and it ends well")
        time.sleep(5)
        m.screenshot("done")
        m.line("lsdisk; echo listed-$((40+2))")
        check(m.expect("listed-42", 120), "the disks are listed again")
    finally:
        m.stop()
    check(digest(windows) == before[1], "the Windows disk is byte-identical")
    check(digest(data) != before[0], "the chosen disk was written")
    check("EXCEPTION" not in m.log.decode("latin1"), "no fault while installing")

    m = Machine("installed", nvme(0, data, "DATADISK0001"))
    try:
        def said(words, timeout):                       # the boot's lines come in no fixed order
            m.pos = 0
            return m.expect(words, timeout)

        check(said("listing finished", 600), "the firmware starts the installed disk")
        check(said("part 1: EFI system, 67M, FAT", 1), "the installed disk has its system partition")
        check(said("the system disk is the internal disk this system was started from", 60),
              "the system runs from its own data volume")
        check(said("login: ", 120), "it comes up")
        with open(data, "rb") as f:                     # the UEFI stage's BOOT.LOG on the system partition
            check(b"this is the image of system slot A" in f.read(65 << 20), "the loader started the image of slot A")
        m.pos = len(m.log)
        m.line("root")
        check(m.expect("# "), "a shell on the installed system")
        m.line("echo kept-$((40+2)) > /root/keep; sync; echo wrote-$((40+2))")
        check(m.expect("wrote-42", 120), "it writes a file")
        time.sleep(3)
    finally:
        m.stop()                                        # a power cut: what was synced must stay

    m = Machine("again", nvme(0, data, "DATADISK0001"))
    try:
        check(m.expect("login: "), "it starts again")
        m.line("root")
        m.expect("# ")
        m.line("cat /root/keep")
        check(m.expect("kept-42", 60), "the file is still there")
        check("EXCEPTION" not in m.log.decode("latin1"), "no fault on the installed system")
    finally:
        m.stop()
    if os.environ.get("KEEP_INSTALLED"):            # for tools/installed-update-test.py, before it is used again
        keep_sparse(data, os.environ["KEEP_INSTALLED"])
    m = Machine("menu", nvme(0, data, "DATADISK0001"))
    try:
        first_start(m)
        check(not offered(m), "the installed system has no installer")
        for by_hand in ("installer", "/system/apps/installer"):
            at = len(m.log)
            m.line(f"{by_hand}; echo ran-$((40+2))")
            m.expect("ran-42", 60)
            check("not found" in m.log[at:].decode("latin1"), f"{by_hand} does not start by hand")
    finally:
        m.stop()
    cut_off(stick, data, windows)
    m = Machine("windows", stick + nvme(0, data, "DATADISK0001") + nvme(1, windows, "WINDISK00002"))
    try:                                                # nothing is locked: the Windows disk is warned about, then taken
        session(m)
        ask_to_install(m, serial="0002", downs=2)
        check(press_y(m, "[disks] MeoOS is installed") or m.expect("[disks] MeoOS is installed", 900),
              "the Windows disk is chosen and installed onto")
        time.sleep(3)
        m.screenshot("windows-done")
    finally:
        m.stop()
    for f in (system, data, windows):
        os.remove(f)
    for f in os.listdir(OUT):
        if f.endswith(".vars"):
            os.remove(os.path.join(OUT, f))
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
