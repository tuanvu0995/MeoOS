#!/usr/bin/env python3
"""Test of "No driver found" and of drivers from the MeoOS and an added repository (docs/drivers/missing-drivers.md) in QEMU, on amd64.

    make SOC=qemu-pc MODULES=1 TEST=1 TESTS=1 DRIVER_REPO=/data/drivers BUILD=<dir> all module-tests
    tools/missing-driver-test.py <dir>

The machine has two cards MeoOS has no driver for: a network card (RTL8139), for which the test repository, a folder
of the machine's own disk, offers a stand-in driver, and a sound card (ES1370), for which nobody has one.
Through the screen, as an administrator with a password: the notice, its button, Software's Drivers tab without a
repository and with one, the install with the password, the restart, the driver at work. From the console: what
must be refused. Then the same driver from a repository a user added, signed by that repository's own key. Screenshots are written to <dir>/missing-driver-test. No network, no ports, no sound."""
import hashlib, os, re, shutil, subprocess, sys, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tests"))
os.environ["ARCH"] = "amd64"
from c3test.vm import Vm, TestFailure, wait_for          # noqa: E402
sys.path.insert(0, os.path.join(ROOT, "tools"))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'sdk', 'tools'))   # the SDK's tools
import c3pkg, c3sign, kmod                              # noqa: E402

BUILD = os.path.abspath(sys.argv[1])
OUT = os.path.join(BUILD, "missing-driver-test")
SENFS = os.path.join(ROOT, "senfs", "build", "senfs")
KEYS = os.path.join(BUILD, "keys")
OWN_KEYS = {name: os.urandom(32) for name in ("owner", "stranger")}     # the image trusts neither
ADMIN, PASSWORD = "adam", "c3os-secret"
NET, SOUND = "pci 10ec:8139", "pci 1274:5000"
COMMUNITY = "Community drivers"
INTERFACE_AT = 8 + 12 * 4                               # struct kmod_header, include/kmod.h
failures = 0


def check(what, ok, detail=""):
    global failures
    print(("ok   " if ok else "FAIL ") + what + ("" if ok else "\n     " + str(detail).strip()[-1500:].replace("\n", "\n     ")), flush=True)
    failures += not ok


def tool(*args):
    subprocess.run([sys.executable, *args], check=True, stdout=subprocess.DEVNULL)


def key_file(key):
    if key not in OWN_KEYS:
        return os.path.join(KEYS, key)
    path = os.path.join(OUT, key + ".key")
    with open(path, "w") as f:
        f.write(OWN_KEYS[key].hex())
    return path


def signed_again(module, key, interface=None):
    """Sign the module with another key; `interface`: say that it was built for that kernel."""
    with open(module, "rb") as f:
        body = bytearray(f.read()[:-64])
    if interface:
        body[INTERFACE_AT:INTERFACE_AT + 32] = interface
    seed = OWN_KEYS.get(key) or c3pkg.load_seed(os.path.join(KEYS, key))
    with open(module, "wb") as f:
        f.write(bytes(body) + c3sign.sign(seed, kmod.PURPOSE + hashlib.sha256(body).digest()))


def repository(name, serial, key="pkg-test-vendor.key", damage=False, signer=None, interface=None, community=False):
    """A folder with the driver and its signed list. `signer`: the key of the module, if not the vendor's."""
    folder = os.path.join(OUT, name)
    os.makedirs(folder)
    module = os.path.join(folder, "rtl8139.kmod")
    shutil.copy(os.path.join(BUILD, "modules", "test", "edu", "rtl8139.kmod"), module)
    if signer or interface:
        signed_again(module, signer or "pkg-test-vendor.key", interface)
    if community:
        tool(os.path.join(ROOT, "tools", "c3repo.py"), "build", folder, "--key", key_file(key),
             "--name", COMMUNITY, "--owner", "Test Owner", "--serial", str(serial))
    tool(os.path.join(ROOT, "tools", "c3repo.py"), "drivers", folder, "--key", key_file(key),
         "--title", "rtl8139=Realtek RTL8139", "--serial", str(serial))
    if damage:                                      # after the list was made: the file is not the listed one
        with open(module, "r+b") as f:
            f.seek(300)
            byte = f.read(1)
            f.seek(300)
            f.write(bytes([byte[0] ^ 1]))
    return folder


def put(vm, folder, target):
    for name in os.listdir(folder):
        tool(os.path.join(ROOT, "tools", "disk-file.py"), "--senfs", SENFS, "put", vm.disk, os.path.join(folder, name),
             target + "/" + name)


def shows(vm, label, timeout=15.0, exact=True):
    try:
        vm.wait_text(label, exact=exact, timeout=timeout)
        return True
    except TestFailure:
        print("     on screen:", sorted({t.s for t in vm.texts()}))
        return False


def desktop(vm):
    """The desktop of the administrator, who has a password."""
    if vm.sh("id " + ADMIN)[0]:
        vm.sh("useradd " + ADMIN, ok=True)
        mark = vm.mark()
        vm.send("passwd %s\r" % ADMIN)
        vm.expect("New password: ", 60, mark=mark)
        vm.send(PASSWORD + "\r")
        vm.expect("Retype new password: ", 60, mark=mark)
        vm.send(PASSWORD + "\r")
        vm.expect("updated successfully", 120, mark=mark)
        vm.sh("admin add " + ADMIN, ok=True)
    vm.sh("session logout")
    wait_for(lambda: "none" in vm.sh("session")[1], 60, what="the login screen")
    wait_for(lambda: vm.sh("session login %s -n" % ADMIN)[0] == 0, 60, step=1, what="the administrator's desktop")
    vm.desktop_user = ADMIN
    time.sleep(3)


def software(vm):
    """Software as the administrator at the screen: a program of root would not be asked for a password."""
    before = {w.id for w in vm.windows()}
    mark = vm.mark()
    vm.send("su %s\r" % ADMIN)
    vm.expect(r"\$ ", 10, mark=mark)
    vm.sh("software --drivers &")
    mark = vm.mark()
    vm.send("exit\r")
    vm.expect(r"# ", 10, mark=mark)
    return wait_for(lambda: next((w for w in vm.windows() if w.id not in before and "Software" in w.title), None), 40,
                    what="the window of Software")


def approved(vm, cmd, question):
    """Run cmd on the console; it asks the administrator at the screen, also for root."""
    mark = vm.mark()
    vm.send(cmd + '; echo @@"$?"@@\r')
    time.sleep(3)                       # the console is busy with cmd: the screen cannot be read as text now
    vm.screendump("approve-" + cmd.split()[1])
    vm.type(PASSWORD + "\n")
    m = vm.expect(r"@@(\d+)@@\r?\n.*?[#$] ", 60, mark=mark, what="the end of %r (%s)" % (cmd, question))
    check(question, m.group(1) == "0", vm.since(mark))


def drivers(vm):
    return vm.sh("pkg driver", 60)[1]


shutil.rmtree(OUT, ignore_errors=True)
os.makedirs(OUT)
subprocess.run(["make", "-s", "-C", os.path.join(ROOT, "senfs"), "tool", "BUILD=build"], check=True)
vm = Vm(OUT, kernel=os.path.join(BUILD, "c3os.bin"))
vm.extra_args = ["-device", "rtl8139", "-audiodev", "none,id=a0", "-device", "ES1370,audiodev=a0"]
try:
    # ---- 1. no repository yet ----
    vm.boot(fresh_disk=True, timeout=300)
    print(vm.out("cat /proc/hardware"))
    print(vm.out("cat /proc/modules"))
    # root's desktop may have been told already: this is the test of the notice, so forget it
    desktop(vm)
    check("the notice comes", shows(vm, "No driver found", 60))
    check("it names the devices, not a promise", shows(vm, "and 1 more", exact=False))
    vm.screendump("notice")
    vm.click_text("Open Software", timeout=10)
    check("its button opens the Drivers tab", shows(vm, "Cannot check", 40))
    time.sleep(1)
    vm.screendump("cannot-check")
    check("without a list nothing is called unsupported", not vm.has_text("Not supported yet"))
    check("both devices were remembered", all(i in vm.out("cat /data/system/drivers/noticed") for i in (NET, SOUND)))
    vm.sh("mkdir /data/drivers /data/r-third /data/r-damaged /data/r-old", ok=True)
    vm.sh("sync")
    vm.stop()

    # ---- 2. what must be refused, from the console ----
    put(vm, repository("good", 5), "/data/drivers")
    put(vm, repository("third", 9, "pkg-test.key"), "/data/r-third")
    put(vm, repository("damaged", 6, damage=True), "/data/r-damaged")
    put(vm, repository("old", 4), "/data/r-old")
    vm.boot(timeout=300)
    vm.sh("chmod 755 /data/drivers; cp -r /data/drivers /data/r-good")
    t = drivers(vm)
    check("the driver is offered for the network card", re.search(r"available\trtl8139\tRealtek RTL8139\t.*\t%s\tNetwork card" % NET, t), t)
    check("the sound card is not supported yet", "unsupported\t%s\tSound card" % SOUND in t, t)
    for name, what, why in (("third", "a list signed by another key", "signature"), ("old", "an older list", "older")):
        vm.sh("cp /data/r-%s/* /data/drivers/" % name, ok=True)
        t = drivers(vm)
        check(what + " is refused, and nothing is called unsupported", why in t and "available" not in t and "unsupported" not in t, t)
    vm.sh("cp /data/r-damaged/* /data/drivers/", ok=True)
    st, t = vm.sh("pkg driver install rtl8139", 60)
    check("a file that is not the listed one is refused", st != 0 and "installed" not in t, t)
    check("and nothing was installed", "rtl8139" not in vm.out("cat /proc/modules"))
    # a newer list again: the damaged repository's serial was 6
    vm.stop()
    put(vm, repository("newer", 7), "/data/drivers")

    # ---- 3. install through the screen ----
    vm.boot(timeout=300)
    vm.sh("chmod 755 /data/drivers; chmod 644 /data/drivers/*", ok=True)
    desktop(vm)
    time.sleep(45)
    check("the notice does not come twice", not vm.has_text("No driver found"))
    window = software(vm)
    check("Driver available", shows(vm, "Driver available", 30))
    check("Not supported yet", shows(vm, "Not supported yet"))
    vm.screendump("available")
    vm.click_text("Install", window)
    check("the administrator is asked, with the driver's name", shows(vm, "Install driver rtl8139?", 30))
    time.sleep(1)
    vm.screendump("password")
    vm.key("esc")
    check("without the password it is not installed", shows(vm, "an administrator did not approve it", 20, exact=False)
          and "rtl8139" not in vm.out("cat /proc/modules"))
    vm.screendump("not-approved")
    vm.key("esc")
    time.sleep(1)
    vm.click_text("Install", window)
    shows(vm, "Install driver rtl8139?", 30)
    time.sleep(1)
    vm.type(PASSWORD + "\n")
    check("Restart to finish", shows(vm, "Restart to finish", 40))
    vm.screendump("restart")
    check("the kernel says so too", re.search(r"^rtl8139 \d+ installed", vm.out("cat /proc/modules"), re.M), vm.out("cat /proc/modules"))
    mark = vm.mark()
    vm.click_text("Restart", window)
    check("a question first", shows(vm, "Restart now?"))
    vm.screendump("restart-question")
    # the lower one: the dialog's, not the one of the row behind it, which may be drawn later
    vm.click(*max((t for t in vm.texts() if t.s == "Restart"), key=lambda t: t.y).center)
    vm.expect(r"meoos login: ", 300, mark=mark, what="the login prompt after the restart")
    check("the driver has its device", "[rtl8139] this driver has the device" in vm.since(mark), vm.since(mark))
    vm.login()

    # ---- 4. afterwards ----
    t = vm.out("cat /proc/modules")
    check("it is started", re.search(r"^rtl8139 \d+ started", t, re.M), t)
    t = drivers(vm)
    check("only the sound card is left", NET not in t and SOUND in t, t)
    st, t = vm.sh("pkg driver remove rtl8139", 60)
    check("it can be removed", st == 0, t)
    t = drivers(vm)
    check("removed: a restart is asked for, or it is offered again", "rtl8139" in t, t)
    vm.sh("mkdir /data/community /data/r-wrong", ok=True)
    vm.sh("sync")
    vm.stop()

    # ---- 5. a repository the user added ----
    # MeoOS's list has the driver for another kernel only, so it offers nothing here
    put(vm, repository("other-kernel", 8, interface=bytes(32)), "/data/drivers")
    put(vm, repository("community", 1, "owner", signer="owner", community=True), "/data/community")
    put(vm, repository("wrong", 2, "owner", signer="stranger", community=True), "/data/r-wrong")
    vm.boot(timeout=300)
    vm.sh("chmod 755 /data/drivers /data/community; chmod 644 /data/drivers/* /data/community/*", ok=True)
    t = drivers(vm)
    check("before it is added, its driver is not offered", "available" not in t and "unsupported\t" + NET in t, t)
    vm.sh("cp -r /data/community /data/r-right", ok=True)
    desktop(vm)
    approved(vm, "pkg repo add /data/community", "Add %s?" % COMMUNITY)
    t = drivers(vm)
    offer = re.search(r"available\trtl8139\t.*\t([0-9a-f]{32})\t" + COMMUNITY, t)
    check("then it is, with the repository's name", offer, t)
    check("without the repository it cannot be had", vm.sh("pkg driver install rtl8139", 60)[0] != 0)
    vm.sh("cp /data/r-wrong/* /data/community/", ok=True)
    st, t = vm.sh("pkg driver install rtl8139 %s" % (offer.group(1) if offer else "-"), 60)
    check("a driver signed by a key the repository does not name is refused", st != 0 and "sign" in t, t)
    vm.stop()
    put(vm, repository("community-3", 3, "owner", signer="owner", community=True), "/data/community")
    vm.boot(timeout=300)
    vm.sh("chmod 644 /data/community/*", ok=True)
    desktop(vm)
    window = software(vm)
    check("it is offered on the page", shows(vm, "Driver available", 30))
    vm.screendump("community-available")
    vm.click_text("Install", window)
    check("the administrator is asked", shows(vm, "Install driver rtl8139?", 30))
    check("and told where it comes from", shows(vm, "/data/community", exact=False)
          and shows(vm, "Not checked by MeoOS", exact=False))
    check("and what a driver may do", shows(vm, "It gets full control of the computer."))
    time.sleep(1)
    vm.screendump("community-password")
    vm.type(PASSWORD + "\n")
    check("it is installed", shows(vm, "Restart to finish", 40))
    vm.sh("sync")
    vm.stop()
    vm.boot(timeout=300)
    t = vm.out("cat /proc/modules")
    check("it is started", re.search(r"^rtl8139 \d+ started", t, re.M), t)
    desktop(vm)
    approved(vm, "pkg repo remove '%s'" % COMMUNITY, "Remove %s?" % COMMUNITY)
    vm.sh("sync")
    vm.stop()
    vm.boot(timeout=300)
    t = vm.out("cat /proc/modules")
    check("without its repository it is not used", "its repository was removed" in t and not re.search(r"^rtl8139 \d+ started", t, re.M), t)
finally:
    vm.stop()
print("%d failed" % failures)
sys.exit(1 if failures else 0)
