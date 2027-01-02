#!/usr/bin/env python3
"""Test of loadable driver modules (docs/drivers/driver-modules.md) in QEMU.

    make SOC=qemu-pc AUDIO=1 MODULES=1 MODULES_ALSO=usb_hid BUILD=<dir> all module-tests
    tools/module-qemu-test.py <dir> [--log file]

One disk and one kernel file through all starts. Every driver that is a module is used through its device:
  network   vnet (virtio-net) and e1000e (QEMU's 82574L): a 4 MB file is fetched from this computer and compared
  input     vinput (virtio keyboard and tablet): key and pointer events sent by QEMU arrive
            usb_hid (a USB keyboard and mouse on an xHCI controller, no virtio input): the same
  usb_bt    is loaded and started; QEMU has no USB Bluetooth adapter, so no device is used
  sound     vsnd (virtio-sound), in a build with AUDIO=1: a tone, heard in QEMU's WAV file
Then, with files only (the kernel file stays the same):
  1. files that must be refused: a changed byte, a third party's signature, another interface, an equal or
     older version, an ordinary user
  2. changed drivers are installed (vnet, vinput, usb_hid, e1000e, vsnd) and work at the next start
  3. a driver that does not start (vnet, vsnd): the image's one takes its place in the same boot
  4. a driver that faults (vnet, vsnd): the system comes up without that device, and the next start uses the
     image's one
  5. a sound driver that brings the system down: after two starts the image's one is back
  6. "module remove": back to the image's drivers
  7. a USB driver that faults, or refuses, when it gets its device: the next start uses the image's one
  8. QEMU's "edu" device, which the image has no driver for: without a driver, with an additional module, with two
     modules for it, with one that faults, without the device; an older one after a removal
  9. a module of format 1, as MeoOS 0.1.4 made them, left on the disk: passed over
The hda module is not used here: tools/audio-qemu-test.py does that.
Uses QEMU's user network (no host port is opened by QEMU) and an HTTP server of its own on a free port of
127.0.0.1. Makes no sound on the host."""
import functools, hashlib, http.server, json, math, os, re, socket, struct, subprocess, sys, threading, time

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
sys.path[:0] = [os.path.join(ROOT, "tests", "arch"), os.path.join(ROOT, "tools")]
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'sdk', 'tools'))   # the SDK's tools
import amd64, c3sign, kmod  # noqa: E402,E401

args = sys.argv[1:]
log = os.path.abspath(args[args.index("--log") + 1]) if "--log" in args else None
build = os.path.abspath(args[0])
kernel = os.path.join(build, amd64.KERNEL)
work = os.path.join(build, "module-test")
os.makedirs(work, exist_ok=True)
disk, wav = os.path.join(work, "disk.img"), os.path.join(work, "sound.wav")
senfs = os.path.join(ROOT, "senfs", "build", "senfs")
subprocess.run(["make", "-s", "-C", os.path.join(ROOT, "senfs"), "tool", "BUILD=build"], check=True)
os.chdir(work)                  # QEMU's control socket is named without a directory: a socket path is short
sound = os.path.exists(os.path.join(build, "modules", "vsnd.kmod"))
failed, console = 0, bytearray()


def check(name, ok, detail=""):
    global failed
    print(("ok   " if ok else "FAIL ") + name + ("\n     " + detail.strip()[-1500:].replace("\n", "\n     ") if not ok else ""), flush=True)
    failed += not ok


class Quiet(http.server.SimpleHTTPRequestHandler):
    def log_message(self, *a):
        pass


with open(os.path.join(work, "blob"), "wb") as f:
    f.write(os.urandom(4 << 20))
blob_digest = hashlib.sha256(open(os.path.join(work, "blob"), "rb").read()).hexdigest()
server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), functools.partial(Quiet, directory=work))
threading.Thread(target=server.serve_forever, daemon=True).start()

USB = ["-device", "nec-usb-xhci,id=xhci", "-device", "usb-kbd,bus=xhci.0", "-device", "usb-mouse,bus=xhci.0"]


class Machine:
    """nic: the network card. usb: a USB keyboard and mouse INSTEAD of the virtio ones, so that what QEMU is told
    to type can only arrive through USB. extra: more devices."""
    def __init__(self, nic=amd64.NIC, usb=False, extra=()):
        if os.path.exists(wav):
            os.remove(wav)
        if os.path.exists("qmp"):
            os.remove("qmp")
        machine = amd64.qemu_args(kernel, disk, amd64.MEMORY)
        if usb:
            for device in ("virtio-keyboard-pci", "virtio-tablet-pci"):
                at = machine.index(device)
                del machine[at - 1:at + 1]
            machine += USB
        for device in extra:
            machine += ["-device", device]
        if sound:
            machine += ["-audiodev", "wav,id=a0,path=%s,out.frequency=48000,out.channels=2,out.format=s16" % wav,
                        "-device", "virtio-sound-pci,audiodev=a0"]
        self.out = bytearray()
        self.p = subprocess.Popen(
            [amd64.QEMU] + machine + amd64.smp_args(2) + ["-netdev", "user,id=n0", "-device", nic + ",netdev=n0"] +
            ["-qmp", "unix:qmp,server,nowait", "-display", "none", "-serial", "stdio", "-monitor", "none", "-no-reboot"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.reader = threading.Thread(target=self.read, daemon=True)
        self.reader.start()
        self.control = None

    def read(self):
        while data := self.p.stdout.read1(4096):
            self.out.extend(data)
            console.extend(data)

    def text(self, start=0):
        return self.out[start:].decode(errors="replace")

    def wait(self, pattern, seconds, start=0):
        end = time.time() + seconds
        while time.time() < end:
            if re.search(pattern, self.text(start)):
                return True
            if self.p.poll() is not None:
                break
            time.sleep(0.1)
        return bool(re.search(pattern, self.text(start)))

    def run(self, command, seconds=60, prompt=r"root@meoos[^\n]*# *$"):
        start = len(self.out)
        self.p.stdin.write((command + "\r").encode())
        self.p.stdin.flush()
        self.wait(prompt, seconds, start)
        return self.text(start)

    def login(self):
        ok = self.wait("login:", 180)
        if ok:
            self.run("root")
        return ok

    def qmp(self, execute, **arguments):
        """A command to QEMU itself (its control socket)."""
        if not self.control:
            s = socket.socket(socket.AF_UNIX)
            s.settimeout(20)
            s.connect("qmp")
            self.control = s.makefile("rw")
            self.control.readline()
            self.qmp("qmp_capabilities")
        self.control.write(json.dumps({"execute": execute, "arguments": arguments}) + "\n")
        self.control.flush()
        while "event" in (answer := json.loads(self.control.readline())):
            pass
        return answer

    def stop(self):
        self.p.terminate()                      # a clean end: QEMU then finishes the WAV file
        try:
            self.p.wait(15)
        except subprocess.TimeoutExpired:
            self.p.kill()
            self.p.wait()
        self.reader.join(5)


def tone_heard(hz):
    """Is the loudest half second of the recording a tone of hz?"""
    data = open(wav, "rb").read() if os.path.exists(wav) else b""
    x = struct.unpack("<%dh" % ((len(data) - 44) // 2), data[44:44 + (len(data) - 44) // 2 * 2])[::2] if len(data) > 44 else ()
    n = 24000
    parts = [x[i:i + n] for i in range(0, len(x) - n, n // 2)]
    if not parts:
        return False, "the recording has %d samples" % len(x)
    part = max(parts, key=lambda p: sum(v * v for v in p[::16]))
    power = sum(v * v for v in part) / n
    w = 2 * math.pi * hz / 48000
    a = 2 / n * math.hypot(sum(v * math.cos(w * i) for i, v in enumerate(part)), sum(v * math.sin(w * i) for i, v in enumerate(part)))
    share = a * a / 2 / power if power else 0
    return a > 500 and share > 0.9, "amplitude %.0f, share of the sound %.2f" % (a, share)


def play(m, name):
    """Stops the machine. Without sound in the build it only does that."""
    if not sound:
        m.stop()
        return
    m.run("volume 100")
    t = m.run("beep 440 2000")
    time.sleep(4)
    m.stop()
    ok, detail = tone_heard(440)
    check(name, ok and "beep:" not in t, detail + "\n" + t)


def fetch(m, name):
    """A file from this computer through the network card, compared with what was sent."""
    t = ""
    for _ in range(30):                         # the address comes from DHCP a moment after the login
        t = m.run("ifconfig")
        if "inet 10.0.2." in t:
            break
        time.sleep(1)
    t += m.run("wget http://%s:%d/blob -O /tmp/blob" % (amd64.HOST_ADDR, server.server_address[1]), 120)
    t += m.run("sha256sum /tmp/blob")
    m.run("rm /tmp/blob")
    check(name, blob_digest in t, t)


def counters(m):
    """inputstat: (events of the virtio keyboard, of the virtio pointer, deepest the ring every driver fills was)."""
    t = m.run("inputstat")
    number = lambda pattern: int((re.search(pattern, t) or [0, -1])[1])
    return number(r"keyboard +(\d+)"), number(r"pointer +(\d+)"), number(r"driver ring: max depth (\d+)"), t


def virtio_input(m, name):
    m.wait(r"\[gui\] ", 60)
    keys, moves, depth, _ = counters(m)
    for down in (True, False):
        m.qmp("input-send-event", events=[{"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": "shift"}}}])
        time.sleep(0.1)
    m.qmp("input-send-event", events=[{"type": "abs", "data": {"axis": "x", "value": 9000}},
                                      {"type": "abs", "data": {"axis": "y", "value": 9000}}])
    time.sleep(1)
    keys2, moves2, depth2, t = counters(m)
    check(name, keys == 0 and moves == 0 and keys2 >= 2 and moves2 >= 2 and depth2 >= 1, t)


def usb_input(m, name):
    m.wait(r"\[usb\] port \d+: mouse", 60)
    _, _, depth, before = counters(m)
    time.sleep(6)       # past the busy rhythm of a controller that is polled: the first report comes to an idle one
    for line in ("sendkey a", "sendkey shift-c", "mouse_move 30 20", "mouse_button 1", "mouse_button 0"):
        m.qmp("human-monitor-command", **{"command-line": line})
    time.sleep(1)
    keys2, moves2, depth2, t = counters(m)
    lost = int((re.search(r"releases lost (\d+)", t) or [0, -1])[1])
    check(name, depth == 0 and depth2 >= 1 and lost == 0 and keys2 == 0 and moves2 == 0, before + t)


def listed(t, name, source, state):
    return bool(re.search(r"^%s +%s .*%s\s*$" % (name, source, state), t, re.M))


def put(source, target):
    subprocess.run([sys.executable, os.path.join(ROOT, "tools", "disk-file.py"), "--senfs", senfs, "put", disk, source, target],
                   check=True, stdout=subprocess.DEVNULL)


def digest():
    return hashlib.sha256(open(kernel, "rb").read()).hexdigest()


def test_module(driver, name):
    return os.path.join(build, "modules", "test", driver, name + ".kmod")


before = digest()
with open(disk, "wb") as f:
    f.truncate(64 << 20)

# ---- the drivers of the system image ----
m = Machine()
check("the system starts", m.login(), m.text())
t = m.run("module")
check("vnet, vinput and usb_bt come from the system image and started",
      all(listed(t, name, "system image", "started") for name in ("vnet", "vinput", "usb_bt")), t)
check("e1000e is not loaded: no card", "e1000e not loaded: this machine has no device for it" in re.sub(" +", " ", t), t)
check("the log says so too", "[module] e1000e: not loaded: this machine has no device for it" in m.text(), m.text())
fetch(m, "vnet: a file arrives whole")
virtio_input(m, "vinput: key and pointer events arrive")
if sound:
    check("vsnd comes from the system image and started", listed(t, "vsnd", "system image", "started"), t)
    check("the sound device is there", "[audio] virtio-sound" in m.text(), m.text())
play(m, "vsnd: the image's driver plays a tone")

m = Machine(nic="e1000e", usb=True)
check("the system starts with an Intel network card and USB input", m.login(), m.text())
t = m.run("module")
check("e1000e and usb_hid started", listed(t, "e1000e", "system image", "started") and listed(t, "usb_hid", "system image", "started"), t)
fetch(m, "e1000e: a file arrives whole")
usb_input(m, "usb_hid: key and mouse events arrive")
m.stop()

# ---- files that must be refused ----
changed = test_module("vnet", "changed")
good = open(changed, "rb").read()
bad = bytearray(good)
bad[200] ^= 1
other = os.path.join(work, "other_interface.c")
source = open(os.path.join(build, "gen", "kmod_interface.c")).read()
first = re.search(r"0x[0-9a-f]{2}", source)[0]
with open(other, "w") as f:
    f.write(source.replace(first, "0x%02x" % (int(first, 16) ^ 1), 1))


image_version = struct.unpack_from("<I", open(os.path.join(build, "modules", "vnet.kmod"), "rb").read(), 52)[0]


def variant(name, interface, key, version=image_version + 1, driver="vnet", source=None):
    out = os.path.join(work, name)
    subprocess.run([sys.executable, os.path.join(ROOT, "tools", "kmod.py"), "build", "--name", driver, "--arch", "2", "--interface",
                    interface, "--exports", os.path.join(build, "gen", "kmod_interface.i"),
                    "--key", key, "--version", str(version), "-o", out, source or changed[:-5] + ".o"], check=True, stdout=subprocess.DEVNULL)
    return out


keys, iface = os.path.join(build, "keys"), os.path.join(build, "gen", "kmod_interface.c")
with open(os.path.join(work, "byte.kmod"), "wb") as f:
    f.write(bad)
put(os.path.join(work, "byte.kmod"), "/data/inbox/byte.kmod")
put(variant("third.kmod", iface, os.path.join(keys, "pkg-test.key")), "/data/inbox/third.kmod")
put(variant("interface.kmod", other, os.path.join(keys, "pkg-test-vendor.key")), "/data/inbox/interface.kmod")
vendor = os.path.join(keys, "pkg-test-vendor.key")
put(variant("equal.kmod", iface, vendor, image_version), "/data/inbox/equal.kmod")
put(variant("older.kmod", iface, vendor, image_version - 1), "/data/inbox/older.kmod")
files = [("vnet", "changed"), ("vnet", "nostart"), ("vnet", "crash"), ("vinput", "changed"), ("usb_hid", "changed"),
         ("usb_hid", "crash"), ("usb_hid", "refuse"), ("e1000e", "changed")]
if sound:
    files += [("vsnd", "changed"), ("vsnd", "nostart"), ("vsnd", "crash"), ("vsnd", "down")]
for driver, name in files:
    put(test_module(driver, name), "/data/inbox/%s-%s.kmod" % (driver, name))

m = Machine()                                   # 1
check("the system starts again", m.login(), m.text())
for name, what in (("byte", "a changed byte"), ("third", "a third party's signature"), ("interface", "another interface")):
    t = m.run("module install /data/inbox/%s.kmod" % name)
    print("     " + " ".join(l.strip() for l in t.splitlines() if l.startswith("module:")))
    check("refused: " + what, "module: " in t and "is installed" not in t, t)
for name in ("equal", "older"):
    t = m.run("module install /data/inbox/%s.kmod" % name)
    check("refused: a module of an %s version" % name, "it is not newer than the one of the system image" in t, t)
m.run("useradd tester")
m.run("su tester", prompt=r"tester@meoos[^\n]*\$ *$")
t = m.run("module install /data/inbox/vnet-changed.kmod", prompt=r"tester@meoos[^\n]*\$ *$")
check("refused: an ordinary user", "is installed" not in t and "root" in t.split("\n", 1)[-1], t)
m.run("exit")
t = m.run("ls /data/system/drivers")
check("nothing was stored", ".kmod" not in t, t)
for driver in ("vnet", "vinput", "usb_hid", "e1000e") + (("vsnd",) if sound else ()):   # 2
    t = m.run("module install /data/inbox/%s-changed.kmod" % driver)
    check("%s: the changed driver is installed" % driver, "is installed" in t, t)
m.stop()

m = Machine()
check("the system starts with the changed drivers", m.login(), m.text())
m.wait(r"\[gui\] ", 60)
t = m.run("module")
for driver in ("vnet", "vinput") + (("vsnd",) if sound else ()):
    check("%s: the installed driver is used" % driver,
          "[%s] this is the changed driver" % driver in m.text() and listed(t, driver, "installed", "started"), t + m.text())
fetch(m, "the changed vnet: a file arrives whole")
virtio_input(m, "the changed vinput: key and pointer events arrive")
time.sleep(35)
t = m.run("ls /data/system/drivers")
check("a start that lasts is not counted", "vnet.kmod" in t and "tries" not in t, t)
play(m, "the changed vsnd plays a tone")

m = Machine(nic="e1000e", usb=True)
check("the system starts with the changed drivers, an Intel network card and USB input", m.login(), m.text())
m.wait(r"\[usb\] port \d+: mouse", 60)
t = m.run("module")
for driver in ("e1000e", "usb_hid"):
    check("%s: the installed driver is used" % driver,
          "[%s] this is the changed driver" % driver in m.text() and listed(t, driver, "installed", "started"), t + m.text())
check("an installed driver without its device is not loaded, nor is the image's",
      "vnet not loaded: this machine has no device for it" in re.sub(" +", " ", t), t)
fetch(m, "the changed e1000e: a file arrives whole")
usb_input(m, "the changed usb_hid: key and mouse events arrive")
for driver in ("vinput", "usb_hid", "e1000e"):
    t = m.run("module remove " + driver)
    check("module remove " + driver, "is removed" in t, t)
m.run("module install /data/inbox/vnet-nostart.kmod")           # 3
if sound:
    m.run("module install /data/inbox/vsnd-nostart.kmod")
m.stop()

m = Machine()
check("the system starts with drivers that do not start", m.login(), m.text())
t = m.run("module")
for driver in ("vnet",) + (("vsnd",) if sound else ()):
    check("%s: the image's driver took its place" % driver,
          "[%s] this driver does not start" % driver in m.text() and listed(t, driver, "system image", "started")
          and "%s: the installed module is not used" % driver in t, t)
fetch(m, "the image's vnet: a file arrives whole")
m.run("module install /data/inbox/vnet-crash.kmod")             # 4
if sound:
    m.run("module install /data/inbox/vsnd-crash.kmod")
play(m, "the image's vsnd plays a tone")

m = Machine()
check("the system starts with drivers that fault", m.login() and "[vnet] this driver faults" in m.text(), m.text())
t = m.run("module")
for driver in ("vnet",) + (("vsnd",) if sound else ()):
    check("%s: the list says so" % driver, listed(t, driver, "installed", "faulted"), t)
t = m.run("ifconfig")
check("there is no network card, and the system runs", "virtio-net" not in t, t)
time.sleep(35)                                  # a start that lasts must not clear this mark
m.stop()
m = Machine()
check("the next start does not use them", m.login() and "this driver faults" not in m.text(), m.text())
t = m.run("module")
for driver in ("vnet",) + (("vsnd",) if sound else ()):
    check("%s: but the image's driver" % driver,
          listed(t, driver, "system image", "started") and "%s: the installed module is not used" % driver in t, t)
fetch(m, "the image's vnet again: a file arrives whole")
t = m.run("module remove vnet")
check("module remove vnet", "is removed" in t, t)
if sound:
    m.run("module install /data/inbox/vsnd-down.kmod")
play(m, "the image's vsnd plays a tone again")

if sound:
    for n in (1, 2):                            # 5
        m = Machine()
        up = m.wait("login:", 60)
        check("start %d with the driver that brings the system down" % n, not up and "brings the system down" in m.text(), m.text())
        m.stop()
    m = Machine()
    check("the third start works", m.login() and "brings the system down" not in m.text(), m.text())
    t = m.run("module")
    check("that driver is given up", listed(t, "vsnd", "system image", "started") and "did not stay up" in t, t)
    t = m.run("module remove vsnd")             # 6
    check("module remove vsnd", "is removed" in t, t)
    m.stop()

# a USB driver that starts well and fails when it gets its device (7)
for name, says, state in (("crash", "this driver faults", "faulted"), ("refuse", "this driver takes no device", "started")):
    m = Machine(nic="e1000e", usb=True)
    m.login()
    t = m.run("module install /data/inbox/usb_hid-%s.kmod" % name)
    check("usb_hid-%s is installed" % name, "is installed" in t, t)
    m.stop()
    m = Machine(nic="e1000e", usb=True)
    check("the system starts with usb_hid-%s" % name, m.login() and m.wait(re.escape(says), 60), m.text())
    check("usb_hid-%s is given up" % name, m.wait("usb_hid: the next start uses the one of the system image", 90), m.text())
    t = m.run("module")
    check("usb_hid-%s: the list says %s" % (name, state), listed(t, "usb_hid", "installed", state), t)
    time.sleep(35)                              # a start that lasts must not clear this mark
    m.stop()
    m = Machine(nic="e1000e", usb=True)
    check("the next start does not use usb_hid-%s" % name, m.login() and says not in m.text(), m.text())
    t = m.run("module")
    check("but the image's usb_hid", listed(t, "usb_hid", "system image", "started")
          and "usb_hid: the installed module is not used" in t, t)
    usb_input(m, "the image's usb_hid after usb_hid-%s: key and mouse events arrive" % name)
    t = m.run("module remove usb_hid")
    check("module remove usb_hid", "is removed" in t, t)
    m.stop()

m = Machine()
m.login()
t = m.run("module")
check("the image's drivers, and nothing installed",
      all(listed(t, name, "system image", "started") for name in ("vnet", "vinput") + (("vsnd",) if sound else ()))
      and "installed " not in t and "is not used" not in t, t)
fetch(m, "a file arrives whole")
play(m, "vsnd plays a tone")

# ---- a device the image has no driver for (8), and a module of the older format (9) ----
def hardware(m):
    """What /proc/hardware says of the edu device: "<driver> <state>"."""
    t = m.run("cat /proc/hardware")
    return (re.search(r"^pci \S+ 1234:11e8 \S+ (.*?)\s*$", t, re.M) or ["", t])[1]


def passed_over(t, name, why):
    return re.search(r"^%s +not loaded: %s\s*$" % (name, why), t, re.M) is not None


edu = test_module("edu", "works")
for source, name in ((edu, "edu"), (test_module("edu", "crash"), "edu-crash"),
                     (variant("edu-older.kmod", iface, vendor, image_version, "edu", edu[:-5] + ".o"), "edu-older"),
                     (test_module("edu", "second"), "second")):
    put(source, "/data/inbox/%s.kmod" % name)
# format 1: a header without the two fields of the device list, correctly signed
new = open(os.path.join(build, "modules", "vnet.kmod"), "rb").read()[:-64]
old = new[:8] + struct.pack("<2I", 1, kmod.HEADER - 8) + new[16:kmod.HEADER - 8] + new[kmod.HEADER:]
old = old[:52] + struct.pack("<I", image_version + 5) + old[56:]
with open(os.path.join(work, "format1.kmod"), "wb") as f:
    f.write(old + c3sign.sign(c3sign.load_seed(vendor), kmod.PURPOSE + hashlib.sha256(old).digest()))
put(os.path.join(work, "format1.kmod"), "/data/inbox/format1.kmod")
put(os.path.join(work, "format1.kmod"), "/data/system/drivers/vnet.kmod")

m = Machine(extra=["edu"])
check("the system starts with an unknown device and an old module", m.login(), m.text())
t = m.run("module")
check("a module of format 1 is passed over, and the image's used", listed(t, "vnet", "system image", "started")
      and "vnet: the installed module is not used: made for an older module format" in t, t)
fetch(m, "the image's vnet instead of the format 1 module: a file arrives whole")
t = m.run("module install /data/inbox/format1.kmod")
check("a module of format 1 cannot be installed", "made for an older module format" in t and "is installed" not in t, t)
m.run("module remove vnet")
check("a device without a driver is reported", hardware(m) == "- none", hardware(m))
t = m.run("sandbox install awk demo Demo")         # a program of the image, confined like any installed app
check("an app is installed", "cannot" not in t and "refused" not in t, t)
t = m.run("demo '{ print }' /proc/version")
check("an installed app reads /proc/version", "MeoOS" in t.split("\n", 1)[-1], t)
t = m.run("demo '{ print }' /proc/hardware")
check("but not /proc/hardware", "1234:11e8" not in t and "1af4" not in t and "enied" in t, t)
t = m.run("module install /data/inbox/edu.kmod")
check("a driver with a new name is installed", "edu is installed" in t and "module remove edu" in t, t)
m.stop()

m = Machine(extra=["edu"])
check("the system starts with the additional driver", m.login() and "[edu] the device answers" in m.text(), m.text())
t = m.run("module")
check("it is listed", listed(t, "edu", "installed", "started"), t)
check("and has the device", hardware(m) == "edu started", hardware(m))
t = m.run("module install /data/inbox/second.kmod")
check("a second driver for the device is installed", "second is installed" in t, t)
m.stop()

m = Machine(extra=["edu"])
check("the system starts with two drivers for one device", m.login(), m.text())
t = m.run("module")
check("one of them is loaded", listed(t, "edu", "installed", "started") and passed_over(t, "second", "another driver has its device: edu")
      and "[edu] the device answers" in m.text() and "[second]" not in m.text(), t + m.text())
m.run("module remove second")
time.sleep(35)                                  # a start that lasts: two short ones in a row give the module up
m.stop()

m = Machine()
check("the system starts without the device", m.login(), m.text())
t = m.run("module")
check("the additional driver is not loaded", passed_over(t, "edu", "this machine has no device for it") and "[edu]" not in m.text(), t)
t = m.run("module install /data/inbox/edu-crash.kmod")
check("a driver that faults is installed", "is installed" in t, t)
m.stop()

m = Machine(extra=["edu"])
check("the system starts with an additional driver that faults", m.login() and "[edu] this driver faults" in m.text(), m.text())
t = m.run("module")
check("the list says so", listed(t, "edu", "installed", "faulted"), t)
m.stop()
m = Machine(extra=["edu"])
check("the next start does not use it", m.login() and "[edu]" not in m.text(), m.text())
t = m.run("module")
check("the device has no working driver again", hardware(m) == "edu skipped" and passed_over(t, "edu", "there is no usable module of it"), hardware(m) + t)
t = m.run("module remove edu")
check("module remove edu", "the next start is without it" in t, t)
t = m.run("module install /data/inbox/edu-older.kmod")
check("an older one is refused after the removal", "a newer version of it was installed before" in t and "is installed" not in t, t)
m.stop()

check("all starts used the same kernel file", digest() == before)
if log:
    with open(log, "wb") as f:
        f.write(console)
os.remove(disk)
print("%d failed" % failed)
sys.exit(1 if failed else 0)
