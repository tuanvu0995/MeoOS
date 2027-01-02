#!/usr/bin/env python3
"""End-to-end test of app packages on QEMU: install, list, Start menu, update, refusals, power cuts, remove.

    make BUILD=build-arm64 && make BUILD=build-arm64 pkg APP=hello-pkg
    make BUILD=build-arm64 pkg-test-samples && make -C senfs tool
    python3 tools/c3pkg/qemu_test.py build-arm64 [output dir]

The check of "software --languages" in a running Software needs a build made with TEST=1.

Uses its own disk image and unix sockets in a private temporary directory (no host ports), and stops only the
QEMU processes it started. Screenshots and the console log go to the output directory (default <build>/pkgtest)."""
import json, os, re, shutil, signal, socket, struct, subprocess, sys, tempfile, threading, time, zlib

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'sdk', 'tools'))   # the SDK's tools
import c3pkg  # noqa: E402

# ARCH=amd64 runs on the PC, with the machine of tests/arch/amd64.py; else ARM64
sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(HERE)), "tests"))
from c3test.vm import load_arch  # noqa: E402

ARCH = load_arch()
PC = os.environ.get("ARCH") == "amd64"
PKG_ARCH = "x86_64" if PC else "aarch64"
SAMPLE_ELF = "pkgs/target/%s/release/hello-pkg" % (ARCH.RUST_TARGET if PC else "aarch64-unknown-none-softfloat")

BUILD = sys.argv[1] if len(sys.argv) > 1 else "build-arm64"
OUT = sys.argv[2] if len(sys.argv) > 2 else os.path.join(BUILD, "pkgtest")
DISK = os.path.join(OUT, "disk.img")
INBOX = "/data/inbox"
results = []


def note(ok, what, detail=""):
    results.append(ok)
    print("%s  %s%s" % ("PASS" if ok else "FAIL", what, ("\n      " + detail.strip().replace("\n", "\n      ")) if detail else ""), flush=True)


class Vm:
    def __init__(self):
        self.dir = tempfile.mkdtemp(prefix="c3pkg")
        self.proc = None
        self.buf = ""
        self.lock = threading.Lock()
        self.more = []                  # further QEMU arguments

    def start(self):
        ser, qmp = os.path.join(self.dir, "ser"), os.path.join(self.dir, "qmp")
        for p in (ser, qmp):
            if os.path.exists(p):
                os.unlink(p)
        common = ["-display", "none", "-monitor", "none", "-S",
                  "-serial", "unix:%s,server=on,wait=off" % ser, "-qmp", "unix:%s,server=on,wait=off" % qmp] + self.more
        if PC:
            machine = [ARCH.QEMU] + ARCH.qemu_args(os.path.join(BUILD, ARCH.KERNEL), DISK, ARCH.MEMORY) + \
                ARCH.smp_args(int(os.environ.get("C3_SMP", "4")))
        else:
            machine = [os.environ.get("QEMU", "qemu-system-aarch64"), "-M", "virt,gic-version=2", "-cpu", "cortex-a57",
                       "-smp", os.environ.get("QEMU_SMP", "2"), "-m", "128M", "-kernel", os.path.join(BUILD, "c3os.elf"),
                       "-device", "ramfb", "-device", "virtio-rng-device", "-device", "virtio-keyboard-device",
                       "-device", "virtio-tablet-device", "-global", "virtio-mmio.force-legacy=false",
                       "-drive", "file=%s,if=none,format=raw,id=hd0" % DISK, "-device", "virtio-blk-device,drive=hd0"]
        self.proc = subprocess.Popen(machine + common, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                                     stderr=subprocess.STDOUT)
        end = time.time() + 10
        while not (os.path.exists(ser) and os.path.exists(qmp)):
            if time.time() > end or self.proc.poll() is not None:
                sys.exit("QEMU did not start")
            time.sleep(0.05)
        self.ser = socket.socket(socket.AF_UNIX); self.ser.connect(ser)
        self.qmp = socket.socket(socket.AF_UNIX); self.qmp.connect(qmp)
        self.qf = self.qmp.makefile("rw")
        self.qf.readline()
        self.q("qmp_capabilities")
        with self.lock:
            self.buf = ""
        threading.Thread(target=self._read, args=(self.ser,), daemon=True).start()
        self.q("cont")

    def _read(self, sock):
        with open(os.path.join(OUT, "serial.log"), "ab") as log:
            while True:
                try:
                    d = sock.recv(65536)
                except OSError:
                    break
                if not d:
                    break
                log.write(d); log.flush()
                with self.lock:
                    self.buf += d.decode("utf-8", "replace")

    def q(self, cmd, **args):
        self.qf.write(json.dumps({"execute": cmd, "arguments": args}) + "\n"); self.qf.flush()
        while True:
            r = json.loads(self.qf.readline())
            if "return" in r or "error" in r:
                return r

    def kill(self):
        """Power cut: the process this object started dies at once."""
        if self.proc and self.proc.poll() is None:
            self.proc.send_signal(signal.SIGKILL)
            self.proc.wait()
        for s in (self.ser, self.qmp):
            try:
                s.close()
            except OSError:
                pass

    def pos(self):
        with self.lock:
            return len(self.buf)

    def expect(self, pattern, timeout=20, start=0):
        end = time.time() + timeout
        while True:
            with self.lock:
                m = re.search(pattern, self.buf[start:], re.S)
            if m:
                return m
            if time.time() > end:
                with self.lock:
                    sys.exit("timed out waiting for %r; console:\n%s" % (pattern, self.buf[-1200:]))
            time.sleep(0.02)

    def boot(self):
        self.start()
        self.expect(r"login: ", 60)
        p = self.pos()
        self.ser.sendall(b"root\r")
        self.expect(r"[#$] ", 20, p)
        time.sleep(1.0)
        with self.lock:
            log = self.buf
        # a signed-in desktop for the checks that look at the screen (docs/ui/login-lock.md, "First start")
        self.sh("useradd desk; session login desk -n")
        time.sleep(1.0)
        return log

    def sh(self, cmd, timeout=60):
        p = self.pos()
        self.ser.sendall((cmd + '; echo @@"$?"@@\r').encode())
        m = self.expect(r"@@(\d+)@@\r?\n", timeout, p)
        with self.lock:
            out = self.buf[p:p + m.start()].replace("\r", "")
        self.expect(r"[#$] ", 10, p + m.end())
        return int(m.group(1)), out.split("\n", 1)[1] if "\n" in out else ""

    def scroll_down(self, x, y):
        """The wheel over (x, y), far enough to reach the end of any list of the tests."""
        ax, ay = int(x * 32767 / 799), int(y * 32767 / 599)
        self.q("input-send-event", events=[{"type": "abs", "data": {"axis": "x", "value": ax}},
                                           {"type": "abs", "data": {"axis": "y", "value": ay}}])
        for _ in range(12):
            for down in (True, False):
                self.q("input-send-event", events=[{"type": "btn", "data": {"down": down, "button": "wheel-down"}}])
            time.sleep(0.05)
        time.sleep(0.8)

    def click(self, x, y):
        ax, ay = int(x * 32767 / 799), int(y * 32767 / 599)
        self.q("input-send-event", events=[{"type": "abs", "data": {"axis": "x", "value": ax}},
                                           {"type": "abs", "data": {"axis": "y", "value": ay}}])
        time.sleep(0.15)
        for down in (True, False):
            self.q("input-send-event", events=[{"type": "btn", "data": {"down": down, "button": "left"}}])
            time.sleep(0.15)

    def shot(self, name):
        ppm = os.path.join(self.dir, "s.ppm")
        time.sleep(0.5)
        self.q("screendump", filename=ppm)
        d = open(ppm, "rb").read()
        m = re.match(rb"P6\s+(\d+)\s+(\d+)\s+255\s", d)
        w, h, rgb = int(m.group(1)), int(m.group(2)), d[m.end():]
        raw = b"".join(b"\0" + rgb[j * w * 3:(j + 1) * w * 3] for j in range(h))
        chunk = lambda t, b: struct.pack(">I", len(b)) + t + b + struct.pack(">I", zlib.crc32(t + b) & 0xffffffff)  # noqa: E731
        path = os.path.join(OUT, name + ".png")
        open(path, "wb").write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) +
                               chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b""))
        return w, h, rgb


SENFS = os.path.join(os.path.dirname(os.path.dirname(HERE)), "senfs", "build", "senfs")   # make -C senfs tool


def put(name, data):
    path = os.path.join(OUT, name)
    open(path, "wb").write(data)
    subprocess.check_call([SENFS, "put", "--parents", DISK, path, "%s/%s" % (INBOX, name)], stdout=subprocess.DEVNULL)
    os.unlink(path)


def must(vm, cmd, timeout=60):
    """A step that later checks depend on. If it fails, that is what is reported, not a wrong result further on."""
    st, out = vm.sh(cmd, timeout)
    if st:
        note(False, "setup step failed: %s" % cmd, out)
    return st == 0


def power_cut(vm, cmd, delay):
    """Start cmd, cut the power after delay seconds, boot again. Returns the boot log and what cmd had printed."""
    p = vm.pos()
    vm.ser.sendall((cmd + "\r").encode())
    time.sleep(delay)
    vm.kill()
    with vm.lock:
        said = vm.buf[p:]
    return vm.boot(), said


def stalled_install(vm, cmd):
    """Run an install while the whole virtual machine is frozen three times for 3 s, as on an overloaded host.
    Only the process this object started is stopped, and it always continues."""
    def freeze():
        for _ in range(3):
            time.sleep(0.5)
            vm.proc.send_signal(signal.SIGSTOP)
            time.sleep(3)
            vm.proc.send_signal(signal.SIGCONT)
    t = threading.Thread(target=freeze)
    t.start()
    try:
        return vm.sh(cmd, 180)
    finally:
        t.join()


# Every state a power cut can leave in /data/apps, made by hand so that none depends on timing (pkg_boot only looks
# at names, so a directory with a pkg.info is enough). id: ({name prefix: version, or None for a directory without
# pkg.info}, the version that must be installed after the boot, or None)
LEFTOVERS = {
    "cut-unpack":   ({".staging-": None}, None),                        # first install, while unpacking
    "cut-ready":    ({".staging-": 2}, None),                           # first install, just before the rename
    "cut-upunpack": ({"": 1, ".staging-": None}, 1),                    # update, while unpacking
    "cut-upready":  ({"": 1, ".staging-": 2}, 1),                       # update, just before the first rename
    "cut-between":  ({".old-": 1, ".staging-": 2}, 1),                  # update, between the two renames
    "cut-swapped":  ({"": 2, ".old-": 1}, 2),                           # update, just after the second rename
    "cut-olddel":   ({"": 2, ".old-": None}, 2),                        # update, while the old version is deleted
    "cut-remove":   ({".trash-": None}, None),                          # removal, while deleting
}


def make_leftovers(vm):
    for app, (dirs, _) in LEFTOVERS.items():
        for prefix, version in dirs.items():
            d = "/data/apps/%s%s" % (prefix, app)
            must(vm, "mkdir %s" % d)
            must(vm, "echo part > %s/app.elf" % d)
            if version:
                must(vm, "echo id=%s > %s/pkg.info" % (app, d))
                must(vm, "echo name=%s >> %s/pkg.info" % (app, d))
                must(vm, "echo version=%d.0.0 >> %s/pkg.info" % (version, d))


def check_leftovers(vm):
    st, out = vm.sh("pkg list; ls -a /data/apps")
    for app, (dirs, version) in LEFTOVERS.items():
        m = re.search(r"^%s\s+(\d+)\.0\.0" % app, out, re.M)
        got = int(m.group(1)) if m else None
        note(got == version, "boot after a power cut, %s (%s): %s" % (
            app, ", ".join(p or "installed" for p in dirs), "version %d is installed" % version if version else "not installed"),
            "" if got == version else out)
        if m:
            must(vm, "pkg remove %s" % app)
    note(not re.search(r"\.(old|staging|trash)-", out), "boot after a power cut: no leftover directories", out)


GRANT = "sandbox allow meo-hello net-listen"


def grant(vm):
    """The answer the sandbox has for meo-hello, the one test package that asks for a permission; None if it knows no such app."""
    m = re.search(r"^meo-hello\s.*net-listen=(\w+)", vm.sh("sandbox list")[1], re.M)
    return m.group(1) if m else None


def half_removed(vm):
    """A removal that got as far as its rename: the app had a permission, and the sandbox has not been told."""
    must(vm, "pkg install %s/meo-hello.c3pkg" % INBOX)
    must(vm, GRANT)
    note(grant(vm) == "allow", "setup: meo-hello has a permission")
    must(vm, "mv /data/apps/meo-hello /data/apps/.trash-meo-hello")


def check_half_removed(vm):
    """After the boot the permission is gone. Then the same without a boot: the next install finishes the removal."""
    st, out = vm.sh("sandbox list; ls -a /data/apps")
    note(grant(vm) is None and ".trash" not in out, "power cut in a removal: the boot drops the app's permissions and its files", out)
    must(vm, "pkg install %s/meo-hello.c3pkg" % INBOX)
    note(grant(vm) == "ask", "a new app of that name has to ask again")
    must(vm, "pkg remove meo-hello")
    half_removed(vm)
    st, out = vm.sh("pkg install %s/meo-hello.c3pkg; ls -a /data/apps" % INBOX)
    note(grant(vm) == "ask" and ".trash" not in out, "unfinished removal, no boot: the next install finishes it first", out)
    half_removed_again = vm.sh("%s; mv /data/apps/meo-hello /data/apps/.trash-meo-hello; pkg remove meo-hello; ls -a /data/apps" % GRANT)[1]
    note(grant(vm) is None and ".trash" not in half_removed_again, "and so does another pkg remove", half_removed_again)
    # an update that stopped between its renames, no boot: the installed version still counts, publisher included
    must(vm, "mv /data/apps/hello-pkg /data/apps/.old-hello-pkg")
    st, out = vm.sh("pkg install --force %s/hello-key2.c3pkg; pkg list; ls -a /data/apps" % INBOX)
    note("not signed by the app's publisher" in out and re.search(r"^hello-pkg\s", out, re.M) is not None and ".old" not in out,
         "unfinished update, no boot: the next install restores the version before and keeps its publisher", out)


def make_shadowed(vm):
    """A package whose name a system update has given to a program of the system: made by hand, as it cannot be installed."""
    d = "/data/apps/permd"
    for cmd in ("mkdir %s", "echo part > %s/app.elf", "echo id=permd > %s/pkg.info", "echo name=Permissions >> %s/pkg.info",
                "echo version=9.0.0 >> %s/pkg.info"):
        must(vm, cmd % d)


def check_shadowed(vm, log):
    """After the boot: one line in the log, the files are there, and nothing uses them."""
    note(log.count("[pkg] permd is not used") == 1, "a package named like a program of the system: the boot says it is not used")
    st, out = vm.sh("pkg list; ls /data/apps")
    note("Permissions" not in out and "9.0.0" not in out and "permd" in out, "it is not listed, and its files are kept", out)
    st, out = vm.sh("pkg info permd")
    note(st == 0 and "part of the system" in out and "9.0.0" not in out, "its name means the program of the system", out)
    st, out = vm.sh("pkg remove permd --purge")
    note(st != 0 and "belongs to the system" in out, "purge is refused: the data folder of that name is the system's", out)
    st, out = vm.sh("pkg remove permd; ls /data/apps")
    note("removed permd" in out and "permd" not in out.split("removed permd", 1)[-1], "pkg remove deletes its files", out)


# The longest paths an app can have (sdk/include/pkg.h): 105 bytes with an id of one character, 75 with one of 31
LONG_IDS = {"z": 105, "a-very-long-app-id-of-31-chars0": 75}


def long_path(n):
    """A path of exactly n bytes below the app's directory, with "+" in it."""
    head = "lib/libstdc++/" if n < 90 else "lib/libstdc++/%s/" % ("d" * 40)
    return head + "f" * (n - len(head))


def longest_paths(vm):
    """Install, update, a leftover of an update and removal of files whose full path is as long as the system takes."""
    for app, n in LONG_IDS.items():
        path = long_path(n)
        for version in ("1", "2"):
            st, out = vm.sh("pkg install %s/long-%d-%s.c3pkg; cat /data/apps/%s/%s" % (INBOX, n, version, app, path))
            note(st == 0 and "version %s of a long path" % version in out,
                 "a path of %d bytes (id of %d): %s" % (n, len(app), "install" if version == "1" else "update"), out)
        st, out = vm.sh("pkg remove %s; ls -a /data/apps" % app)
        note(st == 0 and app not in out.split("removed " + app, 1)[-1], "and removal leaves nothing", out)


def publisher(vm):
    """An app keeps its publisher until it is removed: an update signed by another trusted key is refused, forced or not."""
    may_not = "not signed by the app's publisher"
    key = lambda: re.search(r"signed by (\w+)", vm.sh("pkg info hello-pkg")[1]).group(1)  # noqa: E731
    must(vm, "pkg install --force %s/hello-pkg.c3pkg" % INBOX)
    key1 = key()
    st, out = vm.sh("pkg install %s/hello-1.1.0.c3pkg" % INBOX)
    note(st == 0 and key() == key1, "update signed by the same key", out)
    for force in ("", "--force "):
        st, out = vm.sh("pkg install %s%s/hello-key2.c3pkg; pkg info hello-pkg" % (force, INBOX))
        note(may_not in out and "1.1.0" in out and key1 in out, "update signed by another trusted key %s: refused" % force, out)
    vm.sh("mkdir /root/.appdata; mkdir /root/.appdata/hello-pkg; echo mine > /root/.appdata/hello-pkg/secret")
    must(vm, "pkg remove hello-pkg")
    must(vm, "pkg install %s/hello-pkg.c3pkg" % INBOX)
    note("mine" in vm.sh("cat /root/.appdata/hello-pkg/secret")[1], "the same publisher finds its data again")
    must(vm, "pkg remove hello-pkg")
    st, out = vm.sh("pkg install %s/hello-key2.c3pkg" % INBOX)
    note(st == 0 and key() != key1, "after the app was removed, the other publisher may install one of that name", out)
    st, out = vm.sh("cat /root/.appdata/hello-pkg/secret; ls -a /root/.appdata; cat /root/.appdata/.retired-hello-pkg-1/secret")
    note("No such file" in out and ".retired-hello-pkg-1" in out and out.rstrip().endswith("mine"),
         "and does not get the data left behind: it is set aside", out)
    st, out = vm.sh("pkg install --force %s/hello-pkg.c3pkg" % INBOX)
    note(st != 0 and may_not in out, "and now the first publisher is refused", out)
    must(vm, "pkg remove hello-pkg")
    # an app folder without a readable record: nobody knows whose it is
    must(vm, "pkg install %s/hello-pkg.c3pkg" % INBOX)
    must(vm, "rm /data/apps/hello-pkg/pkg.info")
    st, out = vm.sh("pkg install --force %s/hello-pkg.c3pkg" % INBOX)
    note(st != 0 and may_not in out, "an installed app without its record is not replaced", out)
    must(vm, "pkg remove hello-pkg")
    must(vm, "pkg install %s/hello-pkg.c3pkg" % INBOX)


def signer_class(vm):
    """The two classes of signer: "meo-" ids and restricted permissions are the vendor's."""
    may_not = "not signed by the app's publisher"
    st, out = vm.sh("pkg install %s/meo-other.c3pkg" % INBOX)
    note(st != 0 and may_not in out, "a meo- id signed by a third party is refused", out)
    st, out = vm.sh("pkg install %s/hello-restricted.c3pkg" % INBOX)
    note(st != 0 and "system-only permission" in out, "a third-party app that declares a restricted permission is refused", out)
    st, out = vm.sh("pkg install %s/meo-hello.c3pkg; pkg info meo-hello" % INBOX)
    note(st == 0 and "(system vendor)" in out, "the vendor's app with a meo- id and that permission is installed", out)
    st, out = vm.sh("pkg install %s/vendorname.c3pkg" % INBOX)
    note(st == 0, "the vendor's own package may use a name of the system", out)
    must(vm, "pkg remove updates")
    # what a sandboxed app can learn about the others: hello-pkg is installed, no-such-app is not
    st, out = vm.sh("meo-hello --probe meo-hello hello-pkg no-such-app")
    codes = dict(re.findall(r"probe (\S+) (info=.*)", out))
    note(re.findall(r"listed (\S+)", out) == ["meo-hello"], "a sandboxed app that lists the installed apps sees only itself", out)
    note(codes.get("meo-hello", "").startswith("info=0 icon=0 "), "it can read its own record and icon", out)
    note("hello-pkg" in codes and codes["hello-pkg"] == codes.get("no-such-app") and codes["hello-pkg"].startswith("info=-11 icon=-11 "),
         "an installed app and one that does not exist give it the same answers", out)
    st, out = vm.sh("pkg info hello-pkg")
    note(st == 0, "and its attempt to remove the other app did nothing", out)
    # a server needs "incoming connections" on top of the network, and only the user's yes gives it even to the
    # vendor's app: a program without a window cannot ask
    for grant_first, want, what in ((None, "-13", "without a grant"), ("network", "-13", "with the network grant only"),
                                    ("net-listen", "0", "with incoming connections allowed")):
        if grant_first:
            must(vm, "sandbox allow meo-hello %s" % grant_first)
        st, out = vm.sh("meo-hello --listen")
        note("listen=%s" % want in out.split(), "the vendor's app opens a server %s: %s" % (what, "refused" if want != "0" else "allowed"), out)
    must(vm, "pkg remove meo-hello")
    st, out = vm.sh("pkg install --force %s/hello-vendor.c3pkg" % INBOX)
    note(st != 0 and may_not in out, "third-party app, update signed by the vendor: refused, also with --force", out)
    st, out = vm.sh("pkg verify %s/hello-vendor.c3pkg" % INBOX)
    note(st != 0 and may_not in out, "pkg verify says the same", out)
    st, out = vm.sh("pkg info hello-pkg; ls -a /data/apps")
    note("1.0.0" in out and "(third party)" in out and ".staging" not in out, "the installed version is untouched", out)
    must(vm, "pkg remove hello-pkg")
    must(vm, "pkg install %s/hello-vendor.c3pkg" % INBOX)
    st, out = vm.sh("pkg install --force %s/hello-pkg.c3pkg" % INBOX)
    note(st != 0 and may_not in out, "vendor app, update signed by a third party: refused, also with --force", out)
    must(vm, "pkg remove hello-pkg")
    must(vm, "pkg install %s/hello-pkg.c3pkg" % INBOX)


# The Software windows at their first position on the 800x600 screen. The list (content 558x329 at 65,112): the header,
# then rows of 26 px, the apps of the system first and then the packages; ten rows fit.
ROW_Y = lambda i: 112 + 23 + 23 + 26 * i + 13                     # tab strip, table head; noqa: E731
# the tab of the languages: rows of 28 px right below the tab strip, the button at the right
LANG_Y = lambda i: 112 + 23 + 28 * i + 14                         # noqa: E731
REMOVE_X = 583
VISIBLE_ROWS = 10                   # whole rows of the list at its first size
ICON_BOX = lambda i: (73, ROW_Y(i) - 8, 89, ROW_Y(i) + 8)         # noqa: E731
# The questions are windows of their own, centred over the list (content 358x125 at 165,214; a refusal 358x93 at
# 165,230)
ASK_CANCEL_INSTALL, ASK_INSTALL = (408, 321), (479, 321)
ASK_PURGE, ASK_CANCEL_REMOVE, ASK_REMOVE = (256, 254), (415, 321), (483, 321)
FAILED_OK = (497, 305)
ICON_LIGHT = (0xF7, 0xF4, 0xEC)                                   # the light glyph color of app icons


def menu_has(vm, name, word, color):
    """Open the start menu, type word into its search field and tell whether the first row has an icon tile of
    color. The menu is left open."""
    vm.click(14, 11)
    for letter in word:
        vm.q("send-key", keys=[{"type": "qcode", "data": letter}], **{"hold-time": 40})
        time.sleep(0.2)
    w, h, rgb = vm.shot(name)
    return any(tuple(rgb[(y * w + x) * 3:(y * w + x) * 3 + 3]) == color for y in range(56, 80) for x in range(0, 40))


LANG_CONF = b"format = 1\nname = Demo\nextensions = demo\n"

# What a power cut can leave in /data/languages, made by hand like LEFTOVERS
LANG_LEFTOVERS = {
    "lang-cut-unpack":  ({".staging-": None}, None),
    "lang-cut-between": ({".old-": 1, ".staging-": 2}, 1),
    "lang-cut-swapped": ({"": 2, ".old-": 1}, 2),
    "lang-cut-remove":  ({".trash-": None}, None),
}


def language_packages(seed, vendor, elf):
    """The packages of the language checks: good ones and, by file name, the ones to refuse and why."""
    conf = {"id": "lang-demo", "name": "Demo", "version": "1.0.0"}
    files = [("language.conf", LANG_CONF)]
    pack = lambda c=conf, f=files, k=vendor, check=False: c3pkg.pack(c, f, k, check=check)  # noqa: E731
    good = {"lang-demo.c3pkg": pack(check=True), "lang-demo-2.c3pkg": pack(dict(conf, version="2.0.0"), check=True)}
    bad = {
        "lang-third.c3pkg": (pack(k=seed), "not signed by the app's publisher"),
        "lang-untrusted.c3pkg": (pack(k=os.urandom(32)), "signature"),
        "lang-extra.c3pkg": (pack(f=files + [("readme", b"x")]), "not a valid language package"),
        "lang-appelf.c3pkg": (pack(f=[("app.elf", elf)]), "not a valid language package"),
        "lang-name.c3pkg": (pack(f=[("other.conf", LANG_CONF)]), "not a valid language package"),
        "lang-big.c3pkg": (pack(f=[("language.conf", b"x" * (32 * 1024 + 1))]), "not a valid language package"),
        "lang-elf.c3pkg": (pack(f=[("language.conf", elf[:1000])]), "not a valid language package"),
        "lang-badid.c3pkg": (pack(dict(conf, id="lang-")), "id not allowed"),
        "lang-appid.c3pkg": (pack(dict(conf, id="demo", _flags=4)), "id not allowed"),
        "lang-noflag.c3pkg": (pack(dict(conf, _flags=0), [("app.elf", elf)]), "id not allowed"),
    }
    return good, bad


def languages(vm, bad):
    """Language packages: the folder of the image, install, the folder it goes to, refusals, update, power cuts."""
    st, out = vm.sh("pkg remove lang-rust; pkg remove lang-c; ls /system /system/packages")
    note("lang-c.c3pkg" in out and "lang-rust.c3pkg" in out, "the image ships language packages in /system/packages", out)
    st, out = vm.sh("echo x > /system/packages/lang-c.c3pkg; rm /system/packages/lang-c.c3pkg; touch /system/new; ls /system/packages")
    note("lang-c.c3pkg" in out and "new" not in vm.sh("ls /system")[1], "and the folder cannot be changed, also by root", out)
    st, out = vm.sh("pkg install /system/packages/lang-rust.c3pkg")
    note(st == 0 and "installed lang-rust 1.0.0" in out, "install a language from the image", out)
    st, out = vm.sh("ls -la /data/languages/lang-rust; cat /data/languages/lang-rust/language.conf")
    modes = re.findall(r"^([-d][rwx-]{9}).*\s(language\.conf|pkg\.info)\s*$", out, re.M)
    note(len(modes) == 2 and all("x" not in m for m, _ in modes) and "name = Rust" in out,
         "installed: language.conf and the installer's pkg.info, neither executable", out)
    st, out = vm.sh("pkg list; pkg info lang-rust; ls /data/apps")
    note("lang-rust" in out and "(system vendor)" in out and "lang-rust" not in vm.sh("ls /data/apps")[1],
         "listed and known, and not among the apps", out)
    must(vm, "cp /data/apps/hello-pkg/app.elf /data/languages/lang-rust/program")
    must(vm, "chmod 755 /data/languages/lang-rust/program")
    st, out = vm.sh("/data/languages/lang-rust/program")
    note(st != 0 and "program" not in vm.sh("cat /proc/procs")[1], "no program is ever started from /data/languages", out)
    st, out = vm.sh("lang-rust")
    note(st == 127, "a language is no command", out)

    before = vm.sh("find /data/languages /data/apps")[1]
    for name, (_, why) in bad.items():
        st, out = vm.sh("pkg install %s/%s" % (INBOX, name))
        note(st != 0 and why in out, "refused: %s" % name, out)
    note(before == vm.sh("find /data/languages /data/apps")[1], "refused language packages changed nothing")

    st, out = vm.sh("pkg install %s/lang-demo.c3pkg; pkg install %s/lang-demo-2.c3pkg; pkg install %s/lang-demo.c3pkg" %
                    (INBOX, INBOX, INBOX))
    note("installed lang-demo 2.0.0" in out and "newer version is installed" in out, "update, and no downgrade", out)
    st, out = vm.sh("pkg install --force %s/lang-demo.c3pkg; pkg remove lang-demo; ls -a /data/languages" % INBOX)
    note("removed lang-demo" in out and "lang-demo" not in out.split("removed lang-demo", 1)[-1],
         "downgrade with --force, and removal leaves nothing", out)
    st, out = vm.sh("pkg remove lang-rust; pkg install /system/packages/lang-rust.c3pkg")
    note(st == 0, "a removed language of the image installs again", out)

    for lang, (dirs, _) in LANG_LEFTOVERS.items():
        for prefix, version in dirs.items():
            d = "/data/languages/%s%s" % (prefix, lang)
            must(vm, "mkdir %s" % d)
            must(vm, "echo part > %s/language.conf" % d)
            if version:
                for line in ("id=%s" % lang, "name=%s" % lang, "version=%d.0.0" % version):
                    must(vm, "echo %s >> %s/pkg.info" % (line, d))
    must(vm, "sync")
    vm.kill()
    vm.boot()
    st, out = vm.sh("pkg list; ls -a /data/languages")
    for lang, (dirs, version) in LANG_LEFTOVERS.items():
        m = re.search(r"^%s\s+(\d+)\.0\.0" % lang, out, re.M)
        note((int(m.group(1)) if m else None) == version, "boot after a power cut, %s" % lang, out)
        if m:
            must(vm, "pkg remove %s" % lang)
    note(not re.search(r"\.(old|staging|trash)-", out), "no leftover directories in /data/languages", out)

    # real cuts, at several moments of a short install: the whole language or nothing
    for delay in (0.05, 0.15, 0.4):
        vm.sh("pkg remove lang-c; sync")
        power_cut(vm, "pkg install /system/packages/lang-c.c3pkg", delay)
        st, out = vm.sh("ls -a /data/languages; pkg info lang-c; cat /data/languages/lang-c/language.conf")
        whole = "extensions = c h" in out and "(system vendor)" in out
        note(".staging" not in out and (whole or "lang-c" not in vm.sh("ls /data/languages")[1]),
             "power cut %d ms into an install: %s" % (delay * 1000, "complete" if whole else "no trace"), out)


def software_languages(vm):
    """Software's tab of the languages: Install and Remove without a question."""
    vm.sh("pkg remove lang-rust; pkg remove lang-c")
    running = lambda: len(re.findall(r"\ssoftware\s", vm.sh("cat /proc/procs")[1]))  # noqa: E731
    vm.sh("software &")
    time.sleep(2.5)
    vm.shot("13-software-open")
    # An app's launch while Software is open: the same window changes tab. A shell command would start a program of
    # its own; "winlaunch" (a build with TEST=1) makes the call that apps and the Start menu make.
    st, out = vm.sh("winlaunch 'software --languages'")
    time.sleep(2.5)
    vm.shot("13-languages")
    note(st == 0 and running() == 1, "launching software --languages with Software open: still one Software", out)
    has = lambda name: name in vm.sh("pkg list")[1]  # noqa: E731

    def click_until(row, cond):
        vm.click(REMOVE_X - 6, LANG_Y(row))
        end = time.time() + 30
        while not cond() and time.time() < end:
            time.sleep(0.5)
        time.sleep(1.5)
        return cond()

    note(click_until(1, lambda: has("lang-rust")) and not has("lang-c "), "Software: Install on the Rust row installs it")
    vm.shot("14-languages-installed")
    vm.sh("settings set ui.dark 1")
    time.sleep(2.5)
    vm.shot("15-languages-dark")
    vm.sh("settings set ui.dark 0")
    time.sleep(2.5)
    note(click_until(1, lambda: not has("lang-rust")), "Software: Remove on that row removes it")
    for pid in re.findall(r"^\s*(\d+)\s.*\ssoftware\s", vm.sh("cat /proc/procs")[1], re.M):
        vm.sh("kill %s" % pid)


def software_window(vm):
    """Software: the list with the apps of the system and the packages, the question before an install, Remove with
    and without the app's data, refusals, light and dark, and a user who is not root."""
    def wait(cond, seconds=90):
        end = time.time() + seconds
        while time.time() < end:
            if cond(vm.sh("pkg list")[1]):
                return True
            time.sleep(0.5)
        return False

    def near(rgb, w, box, color):
        x0, y0, x1, y1 = box
        px = lambda x, y: rgb[(y * w + x) * 3:(y * w + x) * 3 + 3]  # noqa: E731
        return any(all(abs(a - b) < 40 for a, b in zip(px(x, y), color)) for y in range(y0, y1) for x in range(x0, x1))

    def colored(rgb, w, x, y):
        px = rgb[(y * w + x) * 3:(y * w + x) * 3 + 3]
        return max(px) - min(px) > 40       # an accent or the danger color, not a background

    def wait_shot(name, cond, seconds=90):
        """The window blocks while the kernel works: look until the screen shows what is expected."""
        end = time.time() + seconds
        while True:
            w, h, rgb = vm.shot(name)
            if cond(rgb, w) or time.time() > end:
                return cond(rgb, w)
            time.sleep(1)

    # the button that acts, clear of its label, is colored
    asked = lambda rgb, w: colored(rgb, w, ASK_INSTALL[0] - 30, ASK_INSTALL[1] - 7)   # noqa: E731
    asked_remove = lambda rgb, w: colored(rgb, w, ASK_REMOVE[0] - 27, ASK_REMOVE[1] - 7)   # noqa: E731
    refused = lambda rgb, w: colored(rgb, w, FAILED_OK[0] - 14, FAILED_OK[1] - 7)     # noqa: E731

    def start(args=""):
        vm.sh("software %s &" % args)
        time.sleep(2.5)

    def package_row(i):
        """Where the i-th package is, the list scrolled to its end."""
        vm.scroll_down(400, ROW_Y(3))
        count = len(re.findall(r"^[a-z0-9-]+\s+\d+\.\d+\.\d+", vm.sh("pkg list")[1], re.M))
        return VISIBLE_ROWS - count + i

    def close():
        for pid in re.findall(r"^\s*(\d+)\s.*\ssoftware\s", vm.sh("cat /proc/procs")[1], re.M):
            vm.sh("kill %s" % pid)
        time.sleep(0.5)

    def remove(row, *then):
        vm.click(REMOVE_X, ROW_Y(row))
        time.sleep(1.5)
        for point in then:
            vm.click(*point)

    st, out = vm.sh("pkg info terminal")
    note(st == 0 and "part of the system" in out and re.search(r"size\s+[1-9]\d+ bytes", out) is not None,
         "pkg info knows the apps of the system, with their size", out)

    start("%s/notes.c3pkg" % INBOX)
    ok = wait_shot("7-software-ask-install", asked)
    vm.click(*ASK_CANCEL_INSTALL)
    time.sleep(1.5)
    w, h, rgb = vm.shot("7-software-cancelled")
    note(ok and "quick-notes" not in vm.sh("pkg list")[1] and not asked(rgb, w), "Software <file>: asks first; Cancel installs nothing")
    close()
    start("%s/notes.c3pkg" % INBOX)
    wait_shot("7-software-ask-install", asked)
    vm.click(*ASK_INSTALL)
    note(wait(lambda out: "quick-notes" in out), "Software <file>: Install installs the package")
    # its data, as a run would leave it: after the install, since data nobody signed for is set aside by one
    vm.sh("mkdir /root/.appdata; mkdir /root/.appdata/quick-notes; echo saved > /root/.appdata/quick-notes/state")
    time.sleep(2)
    vm.shot("8-software-list")
    remove(0)                                                     # an app of the system has no button: nothing opens
    w, h, rgb = vm.shot("8-software-no-remove")
    note(not asked_remove(rgb, w), "Software: no Remove for an app of the system (screenshot 8-software-list.png)")
    first = package_row(0)
    w, h, rgb = vm.shot("8-software-packages")                   # hello-pkg and quick-notes
    note(near(rgb, w, ICON_BOX(first), ICON_LIGHT), "Software: a package shows its own icon (screenshot 8-software-packages.png)")

    remove(package_row(1))
    w, h, rgb = vm.shot("9-software-ask-remove")
    note(asked_remove(rgb, w), "Software: Remove asks in a window over the list (screenshot 9-software-ask-remove.png)")
    vm.click(*ASK_CANCEL_REMOVE)
    time.sleep(1.5)
    note("quick-notes" in vm.sh("pkg list")[1], "Software: Cancel keeps the app")
    remove(package_row(1), ASK_REMOVE)
    gone = wait(lambda out: "quick-notes" not in out)
    note(gone and "saved" in vm.sh("cat /root/.appdata/quick-notes/state")[1], "Software: Remove removes the app and keeps its data")
    must(vm, "pkg install %s/notes.c3pkg" % INBOX)
    time.sleep(2)                                                 # the window reloads its list by itself
    remove(package_row(1), ASK_PURGE, ASK_REMOVE)
    gone = wait(lambda out: "quick-notes" not in out)
    for _ in range(60):                                           # the data goes after the app
        if "quick-notes" not in vm.sh("ls -a /root/.appdata")[1]:
            break
        time.sleep(0.5)
    note(gone and "quick-notes" not in vm.sh("ls -a /root/.appdata")[1], "Software: Remove with \"Also delete its data\" removes both")
    vm.sh("settings set ui.dark 1"); time.sleep(2.5); vm.shot("11-software-dark"); vm.sh("settings set ui.dark 0")
    close()

    before = vm.sh("find /data/apps")[1]
    start("%s/tampered.c3pkg" % INBOX)
    red = wait_shot("10-software-refused", refused)
    note(red and vm.sh("find /data/apps")[1] == before, "Software: a tampered package is refused with the reason, nothing changes")
    close()

    # not root: listing and checking work, installing and removing do not (the kernel refuses, whatever the window does)
    vm.sh("useradd tester")
    p = vm.pos()
    vm.ser.sendall(b"su tester\r")
    vm.expect(r"[#$] ", 10, p)
    st, out = vm.sh("pkg list")
    note(st == 0 and "hello-pkg" in out, "a user who is not root can list the apps", out)
    st, out = vm.sh("pkg install %s/notes.c3pkg; pkg remove hello-pkg" % INBOX)
    note(out.count("only root") == 2, "pkg install and remove are refused for that user", out)
    start("%s/notes.c3pkg" % INBOX)
    wait_shot("12-software-not-root", asked)
    vm.click(*ASK_INSTALL)
    red = wait_shot("12-software-not-root", refused)
    out = vm.sh("pkg list")[1]
    note(red and "quick-notes" not in out, "Software run by that user: install is refused", out)
    close()
    start()
    remove(package_row(0), ASK_REMOVE)                                         # hello-pkg is the only package
    red = wait_shot("12-software-not-root", refused)
    out = vm.sh("pkg list")[1]
    note(red and "hello-pkg" in out, "Software run by that user: remove is refused", out)
    close()
    p = vm.pos()
    vm.ser.sendall(b"exit\r")
    vm.expect(r"# ", 10, p)
    vm.sh("userdel tester")


def as_user(vm, user, cmd):
    """Run cmd in a shell of another account and return what it printed."""
    p = vm.pos()
    vm.ser.sendall(("su %s\r" % user).encode())
    vm.expect(r"[#$] ", 10, p)
    out = vm.sh(cmd)[1]
    p = vm.pos()
    vm.ser.sendall(b"exit\r")
    vm.expect(r"# ", 10, p)
    return out


def alarms_follow_the_app(vm):
    """An app's alarms (docs/system/alarms.md) stay over an update and go with a removal, for every user, also when the
    boot finishes the removal. The second user is never signed in, so nothing but the removal touches its store:
    the check at boot that drops alarms of a missing program reads only the armed user's."""
    other = "keeper"
    install = "pkg install --force %s/%%s.c3pkg" % INBOX
    listing = lambda: (vm.sh("hello-pkg --remind")[1], as_user(vm, other, "hello-pkg --remind"))  # noqa: E731

    def set_both(what):
        out = vm.sh("hello-pkg --remind tea")[1], as_user(vm, other, "hello-pkg --remind tea")
        note(all("reminder tea" in o for o in out), "setup: root and another user have an alarm of the app (%s)" % what,
             "".join(out))

    def gone(what):
        must(vm, install % "hello-pkg")
        out = listing()
        note(all("reminders: 0" in o for o in out), "%s: the app's alarms are gone for every user" % what, "".join(out))

    vm.sh("useradd %s" % other)
    must(vm, install % "hello-pkg")
    set_both("before an update")
    must(vm, install % "hello-1.1.0")
    out = listing()
    note(all("reminder tea" in o for o in out), "an update keeps the app's alarms", "".join(out))
    for flags in ("", " --purge"):
        set_both("before a removal")
        must(vm, "pkg remove hello-pkg" + flags)
        gone("pkg remove%s" % flags)
    set_both("before a power cut")
    must(vm, "mv /data/apps/hello-pkg /data/apps/.trash-hello-pkg")        # a removal cut after its rename
    must(vm, "sync")
    vm.kill()
    vm.boot()
    gone("a removal finished at boot")
    must(vm, "pkg remove hello-pkg")
    vm.sh("userdel %s" % other)


def main():
    shutil.rmtree(OUT, ignore_errors=True)
    os.makedirs(OUT)
    subprocess.check_call([SENFS, "mkfs", DISK, "--create", "128M"], stdout=subprocess.DEVNULL)
    seed = c3pkg.load_seed(os.path.join(BUILD, "keys", "pkg-test.key"))
    vendor = c3pkg.load_seed(os.path.join(BUILD, "keys", "pkg-test-vendor.key"))
    elf = open(os.path.join(BUILD, "pkgs/target/aarch64-unknown-none-softfloat/release/hello-pkg"), "rb").read()
    if elf[:4] != b"\x7fELF":
        sys.exit("build the sample first: make BUILD=%s pkg APP=hello-pkg" % BUILD)
    conf = {"id": "hello-pkg", "name": "Hello Package", "version": "1.0.0", "glyph": "counter", "color": "2e9e6b"}
    icon = c3pkg.load_icon(os.path.join(os.path.dirname(os.path.dirname(HERE)), "rust/pkg-samples/hello-pkg/icon.txt"))
    files = [("app.elf", elf), ("icon.c3icon", icon), ("res/greeting.txt", b"Hello from a resource file inside the package.\n")]
    good = c3pkg.pack(conf, files, seed)
    v = lambda ver: c3pkg.pack(dict(conf, version=ver), files, seed)  # noqa: E731
    tampered = bytearray(good); tampered[len(good) - 80] ^= 1
    x86 = bytearray(elf); x86[18] = 62
    bad = {
        "tampered.c3pkg": (bytes(tampered), "signature"),
        "otherkey.c3pkg": (c3pkg.pack(conf, files, os.urandom(32)), "signature"),
        "dotdot.c3pkg": (c3pkg.pack(conf, files + [("../../etc/owned", b"x")], seed, check=False), "unsafe file path"),
        "abspath.c3pkg": (c3pkg.pack(conf, files + [("/etc/owned", b"x")], seed, check=False), "unsafe file path"),
        "hidden.c3pkg": (c3pkg.pack(conf, files + [("res/../../x", b"x")], seed, check=False), "unsafe file path"),
        "sysname.c3pkg": (c3pkg.pack(dict(conf, id="editor"), files, seed), "belongs to the system"),
        "cmdname.c3pkg": (c3pkg.pack(dict(conf, id="ls"), files, seed), "belongs to the system"),
        "permd.c3pkg": (c3pkg.pack(dict(conf, id="permd"), files, seed), "belongs to the system"),      # the permission service
        "vendorpermd.c3pkg": (c3pkg.pack(dict(conf, id="permd"), files, vendor), "belongs to the system"),
        "nameapp.c3pkg": (c3pkg.pack(dict(conf, id="my-term", name=" terminal "), files, seed), "a name of the system"),
        "nameword.c3pkg": (c3pkg.pack(dict(conf, id="my-sys", name="SYSTEM"), files, seed), "a name of the system"),
        "idword.c3pkg": (c3pkg.pack(dict(conf, id="updates"), files, seed), "a name of the system"),
        "builtin1.c3pkg": (c3pkg.pack(dict(conf, id="exit"), files, seed), "belongs to the system"),
        "builtin2.c3pkg": (c3pkg.pack(dict(conf, id="history"), files, seed), "belongs to the system"),
        "keyword.c3pkg": (c3pkg.pack(dict(conf, id="while"), files, seed), "belongs to the system"),
        "devid.c3pkg": (c3pkg.pack(dict(conf, id="dev-hello"), files, seed, check=False), "id not allowed"),
        "fileid.c3pkg": (c3pkg.pack(dict(conf, id="file-1a2b3c4d"), files, seed, check=False), "id not allowed"),
        "dotid.c3pkg": (c3pkg.pack(dict(conf, id="org.example"), files, seed, check=False), "id not allowed"),
        "x86.c3pkg": (c3pkg.pack(dict(conf, _arch=2), files, seed), "another processor"),
        "x86elf.c3pkg": (c3pkg.pack(conf, [("app.elf", bytes(x86))], seed, check=False), "another processor"),
        "badicon.c3pkg": (c3pkg.pack(conf, [("app.elf", elf), ("icon.c3icon", b"C3IC\2\7\0\0" + bytes(2688))], seed, check=False), "not a valid app icon"),
        "shorticon.c3pkg": (c3pkg.pack(conf, [("app.elf", elf), ("icon.c3icon", icon[:1000])], seed, check=False), "not a valid app icon"),
        "longpath.c3pkg": (c3pkg.pack(conf, files + [(long_path(c3pkg.path_max("hello-pkg") + 1), b"x")], seed, check=False),
                           "too long"),
        "noelf.c3pkg": (c3pkg.pack(conf, [("res/a.txt", b"x")], seed, check=False), "app.elf"),
        "truncated.c3pkg": (good[:len(good) // 2], "not a valid package"),
        "garbage.c3pkg": (os.urandom(5000), "not a valid package"),
    }
    big_files = files + [("res/blob%d.bin" % i, os.urandom(400 * 1024)) for i in range(6)]
    big = lambda ver: c3pkg.pack({"id": "big-app", "name": "Big App", "version": ver}, big_files, seed)  # noqa: E731
    seed2 = c3pkg.load_seed(os.path.join(BUILD, "keys", "pkg-test2.key"))      # stands for another publisher
    put("hello-key2.c3pkg", c3pkg.pack(dict(conf, version="1.2.0"), files, seed2))
    put("hello-1.3.0.c3pkg", v("1.3.0"))
    put("hello-vendor.c3pkg", c3pkg.pack(dict(conf, version="1.4.0"), files, vendor))
    for name in ("meo-hello.c3pkg", "hello-restricted.c3pkg"):                 # make pkg-test-samples
        put(name, open(os.path.join(BUILD, "pkgs", name), "rb").read())
    put("vendorname.c3pkg", c3pkg.pack(dict(conf, id="updates", name="Updates"), files, vendor))
    put("meo-other.c3pkg", c3pkg.pack(dict(conf, id="meo-demo"), files, seed))
    put("notes.c3pkg", c3pkg.pack({"id": "quick-notes", "name": "Quick Notes", "version": "2.3.1"}, [f for f in files if f[0] != "icon.c3icon"], seed))
    put("hello-cli.c3pkg", c3pkg.pack(conf, files + [("app.cli", b"command-line\n")], seed))
    put("hello-pkg.c3pkg", good); put("hello-1.1.0.c3pkg", v("1.1.0")); put("hello-0.9.0.c3pkg", v("0.9.0"))
    put("big-1.c3pkg", big("1.0.0")); put("big-2.c3pkg", big("2.0.0"))
    # big enough to be killed half way
    put("slow.c3pkg", c3pkg.pack({"id": "slow-app", "name": "Slow App", "version": "1.0.0"},
                                 files + [("res/blob.bin", os.urandom(24 << 20))], seed))
    for app, n in LONG_IDS.items():
        assert c3pkg.path_max(app) == n
        for version in ("1", "2"):
            text = ("version %s of a long path\n" % version).encode()
            put("long-%d-%s.c3pkg" % (n, version), c3pkg.pack({"id": app, "name": "Long %d" % n, "version": version},
                                                              [("app.elf", elf), (long_path(n), text)], seed))
    for name, (data, _) in bad.items():
        put(name, data)
    lang_good, lang_bad = language_packages(seed, vendor, elf)
    for name, data in list(lang_good.items()) + [(n, d) for n, (d, _) in lang_bad.items()]:
        put(name, data)

    vm = Vm()
    try:
        vm.boot()
        print(vm.sh("pkg keys")[1].strip())
        st, out = vm.sh("pkg list")
        note(st == 0 and "no apps installed" in out, "fresh system: no apps", out)
        _, free0 = vm.sh("free")
        vm.click(14, 11); vm.shot("1-menu-before"); vm.click(500, 400)

        st, out = vm.sh("pkg verify %s/hello-pkg.c3pkg" % INBOX)
        note(st == 0 and "valid:" in out and "hello-pkg" not in vm.sh("ls /data/apps")[1], "verify checks without writing", out)
        st, out = vm.sh("pkg install %s/hello-pkg.c3pkg" % INBOX)
        note(st == 0 and "installed hello-pkg 1.0.0" in out, "install a valid package", out)
        st, out = vm.sh("pkg list")
        note("hello-pkg" in out and "1.0.0" in out, "list shows it", out)
        st, out = vm.sh("pkg info hello-pkg")
        note(st == 0 and "Hello Package" in out, "info", out)
        st, out = vm.sh("ls -la /data/apps /data/apps/hello-pkg; cat /data/apps/hello-pkg/pkg.info /data/apps/hello-pkg/res/greeting.txt")
        note("app.elf" in out and "pkg.info" in out and "Hello from a resource" in out and ".staging" not in out, "installed layout", out)
        note("icon.c3icon" in out and "icon=1" in out, "the package's icon is installed and recorded in pkg.info", out)
        tile = (0xA3, 0xBE, 0x8C)                                  # the accent of the sample's icon: green
        seen = menu_has(vm, "2-menu-installed", "hello", tile)
        vm.click(500, 400)
        note(seen, "Start menu finds the app, with its icon, right after install (screenshot 2-menu-installed.png)")

        # run it: from the shell, then from the Start menu, as a process of its own
        vm.sh("hello-pkg &")
        time.sleep(1.5)
        procs = vm.sh("cat /proc/procs")[1]
        note("hello-pkg" in procs, "started from the shell as a process", procs)
        vm.shot("4-app-from-shell")
        pid = re.search(r"^\s*(\d+)\s.*hello-pkg", procs, re.M)
        vm.sh("kill %s" % (pid.group(1) if pid else "0"))
        time.sleep(0.5)
        note("hello-pkg" not in vm.sh("cat /proc/procs")[1], "stopped with kill")
        menu_has(vm, "5-menu-open", "hello", tile)
        vm.q("send-key", keys=[{"type": "qcode", "data": "ret"}], **{"hold-time": 40})   # starts the first app found
        time.sleep(1.5)
        procs = vm.sh("cat /proc/procs")[1]
        note("hello-pkg" in procs, "started from the Start menu as a process", procs)
        vm.shot("6-app-from-menu")
        # the same app as a command-line program: installed, runnable, but not offered by the menu
        must(vm, "pkg install %s/hello-cli.c3pkg" % INBOX)
        seen = menu_has(vm, "6-menu-command-line", "hello", tile)
        vm.click(500, 400)
        note(not seen and "cli=1" in vm.sh("cat /data/apps/hello-pkg/pkg.info")[1],
             "a command-line program has no Start menu entry (screenshot 6-menu-command-line.png)")
        st, out = vm.sh("pkg install %s/hello-1.1.0.c3pkg" % INBOX)
        note(st == 0 and "hello-pkg" not in vm.sh("cat /proc/procs")[1], "update stops the running app first", out)
        vm.sh("pkg install --force %s/hello-pkg.c3pkg" % INBOX)

        before = vm.sh("find /data/apps; find /etc -name owned; cat /data/apps/hello-pkg/pkg.info")[1]
        for name, (_, why) in bad.items():
            st, out = vm.sh("pkg install %s/%s" % (INBOX, name))
            note(st != 0 and why in out, "refused: %s" % name, out)
        after = vm.sh("find /data/apps; find /etc -name owned; cat /data/apps/hello-pkg/pkg.info")[1]
        note(before == after, "refused packages changed nothing on the disk", after if before != after else "")

        st, out = vm.sh("pkg install %s/hello-1.1.0.c3pkg; pkg list" % INBOX)
        note("installed hello-pkg 1.1.0" in out and re.search(r"hello-pkg\s+1\.1\.0", out) is not None, "update 1.0.0 -> 1.1.0", out)
        st, out = vm.sh("pkg install %s/hello-0.9.0.c3pkg" % INBOX)
        note(st != 0 and "newer version is installed" in out, "downgrade refused", out)
        st, out = vm.sh("pkg install --force %s/hello-0.9.0.c3pkg; pkg list" % INBOX)
        note(re.search(r"hello-pkg\s+0\.9\.0", out) is not None, "downgrade with --force", out)
        st, out = vm.sh("ls -a /data/apps")
        note(".staging" not in out and ".old" not in out, "no staging or old directories left", out)

        # the state between the two renames of an update: only .old-<id> exists
        must(vm, "mv /data/apps/hello-pkg /data/apps/.old-hello-pkg")
        make_leftovers(vm)
        half_removed(vm)
        make_shadowed(vm)
        must(vm, "sync")                                        # the states made by hand must survive the cut
        vm.kill()
        log = vm.boot()
        st, out = vm.sh("pkg list; ls -a /data/apps")
        note("previous version restored" in log and re.search(r"hello-pkg\s+0\.9\.0", out) is not None and ".old" not in out,
             "power cut between the renames of an update: boot restores the previous version", out)
        check_leftovers(vm)
        check_shadowed(vm, log)
        check_half_removed(vm)

        # power cuts: during a fresh install, then during an update
        t0 = time.time(); st, out = vm.sh("pkg install %s/big-1.c3pkg" % INBOX, 180); t_install = time.time() - t0
        note(st == 0, "install a 2.4 MB package (%.1f s)" % t_install, out)
        m = re.search(r"in (\d+) ms", out)
        print("      2.4 MB package: %s ms in the guest; hello-pkg sample: see above" % (m.group(1) if m else "?"))
        must(vm, "pkg remove big-app")
        for frac in (0.3, 0.6, 0.9):
            log, said = power_cut(vm, "pkg install %s/big-1.c3pkg" % INBOX, t_install * frac)
            if "pkg: " in said:
                note(False, "the install failed before the power cut at %d%%" % (frac * 100), said)
                continue
            st, out = vm.sh("pkg list; ls -a /data/apps")
            cleaned = "[pkg] finished with leftover" in log
            whole = "big-app" in out and vm.sh("pkg info big-app")[0] == 0
            note(".staging" not in out and (whole or "big-app" not in out),
                 "power cut at %d%% of an install: %s" % (frac * 100, "completed app present" if whole else "no trace of the app" + (" (boot cleaned up staging)" if cleaned else "")), out)
            if whole:
                must(vm, "pkg remove big-app")
        for frac in (0.5, 0.97):
            # the check means nothing unless version 1.0.0 really is there when the update starts
            if not re.search(r"version\s+1\.0\.0", vm.sh("pkg info big-app")[1]) and \
                    not must(vm, "pkg install --force %s/big-1.c3pkg" % INBOX, 180):
                continue
            log, said = power_cut(vm, "pkg install %s/big-2.c3pkg" % INBOX, t_install * frac)
            if "pkg: " in said:
                note(False, "the update failed before the power cut at %d%%" % (frac * 100), said)
                continue
            st, out = vm.sh("pkg list; ls -a /data/apps; du -s /data/apps/big-app")
            ver = re.search(r"big-app\s+(\S+)", out)
            sizeok = re.search(r"^\s*(\d+)\s", vm.sh("du -s /data/apps/big-app")[1], re.M)
            note(ver is not None and ver.group(1) in ("1.0.0", "2.0.0") and ".staging" not in out and ".old" not in out
                 and sizeok is not None and int(sizeok.group(1)) > 2300,
                 "power cut at %d%% of an update%s: version %s is installed, complete" % (
                     frac * 100, " (it had finished)" if "installed big-app" in said else "", ver.group(1) if ver else "?"), out)

        # killing the task that installs must not leave the installer locked: the next install would wait for ever
        # on one line: a fast computer finishes the install before a second command could arrive
        pid = re.search(r"^\s*(\d+)\s.*pkg", vm.sh("pkg install %s/slow.c3pkg & ps" % INBOX)[1], re.M)
        vm.sh("kill %s" % (pid.group(1) if pid else "0"))
        st, out = vm.sh("pkg install --force %s/hello-pkg.c3pkg; pkg list" % INBOX, 180)
        note(pid is not None and st == 0 and "hello-pkg" in out, "an install after another one was killed half way", out)
        vm.sh("pkg remove slow-app")                            # the kill waits for the install to finish

        # a host that stalls must slow an install down, not break it (the disk driver once gave up after 2 s)
        st, out = stalled_install(vm, "pkg install --force %s/big-1.c3pkg" % INBOX)
        note(st == 0, "install while the host stalls 3 times for 3 s", out)
        must(vm, "pkg remove big-app")

        longest_paths(vm)
        publisher(vm)
        signer_class(vm)
        software_window(vm)
        languages(vm, lang_bad)
        software_languages(vm)

        # remove
        vm.sh("mkdir /root/.appdata; mkdir /root/.appdata/hello-pkg; echo saved > /root/.appdata/hello-pkg/state")
        vm.sh("hello-pkg &")
        time.sleep(1.5)
        running = "hello-pkg" in vm.sh("cat /proc/procs")[1]
        st, out = vm.sh("pkg remove hello-pkg; pkg list; ls -a /data/apps; cat /root/.appdata/hello-pkg/state")
        procs = vm.sh("cat /proc/procs")[1]
        note(running and "removed hello-pkg" in out and "hello-pkg" not in procs, "remove stops the running app first", out + procs)
        note("no apps installed" in out and "saved" in out, "remove keeps the user's app data", out)
        st, out = vm.sh("hello-pkg")
        note(st == 127, "the removed app is no longer a command", out)
        seen = menu_has(vm, "3-menu-removed", "hello", tile)
        vm.click(500, 400)
        note(not seen, "Start menu no longer shows it (screenshot 3-menu-removed.png)")
        vm.sh("pkg install %s/hello-pkg.c3pkg" % INBOX)
        st, out = vm.sh("pkg remove hello-pkg --purge")
        note("and its data" in out and "hello-pkg" not in vm.sh("ls -a /root/.appdata")[1], "remove --purge deletes the app's data in the users' homes", out)
        st, out = vm.sh("pkg remove hello-pkg")
        note(st != 0 and "not installed" in out, "removing an app that is not installed", out)
        alarms_follow_the_app(vm)
        _, free1 = vm.sh("free")
        print("      free before:\n%s      free after:\n%s" % (free0, free1))
        vm.kill()
        vm.boot()
        st, out = vm.sh("pkg list; ls -a /data/apps")
        note("no apps installed" in out and "hello" not in out, "still gone after a reboot", out)
    finally:
        vm.kill()
        shutil.rmtree(vm.dir, ignore_errors=True)
    print("\n%d checks, %d failed" % (len(results), results.count(False)))
    sys.exit(1 if False in results else 0)


if __name__ == "__main__":
    main()
