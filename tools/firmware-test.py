#!/usr/bin/env python3
"""Test of installing device firmware (docs/drivers/firmware.md) in QEMU, on amd64.

    make SOC=qemu-pc MODULES=1 TEST=1 TESTS=1 BUILD=<dir> all module-tests
    tools/firmware-test.py <dir>

The machine has a network card MeoOS has no driver for (RTL8139) and QEMU's "edu" device, whose stand-in driver
(tests/kmod/edu/firmware.c) needs a file. As an administrator at the screen, with no network: "Add file" in Software's
Drivers tab installs both drivers from files, the tab then says which firmware is missing, and "Add file" installs it;
after each restart the drivers have what they asked for. From the console: `pkg firmware`, and what must be refused. Screenshots are written to
<dir>/firmware-test. No network, no ports, no sound."""
import os, shutil, subprocess, sys, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tests"))
os.environ["ARCH"] = "amd64"
from c3test.vm import Vm, TestFailure, wait_for          # noqa: E402

BUILD = os.path.abspath(sys.argv[1])
OUT = os.path.join(BUILD, "firmware-test")
ADMIN, PASSWORD = "adam", "c3os-secret"
NAME = "edu/edu.bin"
FILE = "/home/%s/Documents/edu.bin" % ADMIN
SENFS = os.path.join(ROOT, "senfs", "build", "senfs")
failures = 0


def check(what, ok, detail=""):
    global failures
    print(("ok   " if ok else "FAIL ") + what + ("" if ok else "\n     " + str(detail).strip()[-1500:].replace("\n", "\n     ")), flush=True)
    failures += not ok


def shows(vm, label, timeout=15.0, exact=True):
    try:
        vm.wait_text(label, exact=exact, timeout=timeout)
        return True
    except TestFailure:
        print("     on screen:", sorted({t.s for t in vm.texts()}))
        return False


def desktop(vm):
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


def settle(vm):
    """A module that was installed counts as good only after the system stayed up with it (kernel/module.c): stopping
    the machine sooner would leave it out of the next start."""
    time.sleep(40)
    vm.sh("sync")
    vm.stop()


def software(vm):
    """Software's Drivers tab as the administrator at the screen, not root: the system asks for the password."""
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


def pick(vm, window, name, row=False):
    """"Add file", of the list or of the device's row, then the file of the user's Documents in the dialog."""
    time.sleep(1)
    buttons = sorted((t for t in vm.texts() if t.s == "Add file"), key=lambda t: t.y)
    before = {w.id for w in vm.windows()}
    vm.click(*buttons[1 if row else 0].center)
    wait_for(lambda: next((w for w in vm.windows() if w.id not in before), None), 40, what="the file dialog")
    time.sleep(1)
    vm.click(*vm.wait_text(name, timeout=20).center, double=True)


shutil.rmtree(OUT, ignore_errors=True)
os.makedirs(OUT)
subprocess.run(["make", "-s", "-C", os.path.join(ROOT, "senfs"), "tool", "BUILD=build"], check=True)
vm = Vm(OUT, kernel=os.path.join(BUILD, "c3os.bin"))
vm.extra_args = ["-device", "edu", "-device", "rtl8139"]
try:
    vm.boot(fresh_disk=True, timeout=300)
    desktop(vm)
    vm.sh("sync")
    vm.stop()
    # the files a user would bring on a stick, in the folder the file dialog opens in
    files = {"rtl8139.kmod": os.path.join(BUILD, "modules", "test", "edu", "rtl8139.kmod"),
             "edu.kmod": os.path.join(BUILD, "modules", "test", "edu", "firmware.kmod")}
    with open(files["rtl8139.kmod"], "rb") as f:
        damaged = bytearray(f.read())
    damaged[300] ^= 1
    for name, data in (("edu.bin", b"test firmware\n" * 10), ("damaged.kmod", bytes(damaged))):
        files[name] = os.path.join(OUT, name)
        with open(files[name], "wb") as f:
            f.write(data)
    for name, host in files.items():
        subprocess.run([SENFS, "put", vm.disk, host, "/home/%s/Documents/%s" % (ADMIN, name), "--parents", "--mode", "644"],
                       check=True)

    # ---- 1. drivers from files, with no network ----
    vm.boot(timeout=300)
    desktop(vm)
    window = software(vm)
    check("the network card has no driver and no list", shows(vm, "Cannot check", 60))
    vm.screendump("no-driver")
    pick(vm, window, "damaged.kmod")
    check("the administrator is asked", shows(vm, "Install driver rtl8139?", 30))
    time.sleep(1)
    vm.type(PASSWORD + "\n")
    check("a damaged driver is refused", shows(vm, "Could not install damaged.kmod", 30))
    vm.screendump("damaged")
    vm.key("esc")
    pick(vm, window, "rtl8139.kmod")
    check("the driver's name is asked about", shows(vm, "Install driver rtl8139?", 30))
    time.sleep(1)
    vm.screendump("driver-password")
    vm.type(PASSWORD + "\n")
    check("the device's row says Restart to finish", shows(vm, "Restart to finish", 40) and shows(vm, "pci 10ec:8139"))
    vm.screendump("driver-restart")
    pick(vm, window, "edu.kmod")
    shows(vm, "Install driver edu?", 30)
    time.sleep(1)
    vm.type(PASSWORD + "\n")
    check("the second driver is installed", shows(vm, "edu", 40))
    t = vm.out("cat /proc/modules")
    check("the kernel has both", "rtl8139" in t and "edu" in t, t)
    vm.sh("sync")
    vm.stop()

    # ---- 2. the driver asks for its file ----
    vm.boot(timeout=300)
    check("the network driver has its device", "[rtl8139] this driver has the device" in vm.since(0), vm.since(0))
    t = vm.out("cat /proc/firmware")
    check("the file is asked for", "missing edu %s Test device" % NAME in t, t)
    t = vm.sh("pkg firmware", 60)[1]
    check("pkg firmware lists it", "missing\t%s\tTest device" % NAME in t, t)
    st, t = vm.sh("pkg firmware install %s ../../etc/x" % FILE, 60)
    check("a name that leaves the folder is refused", st != 0 and "not a firmware file name" in t, t)
    desktop(vm)
    window = software(vm)
    check("Needs firmware", shows(vm, "Needs firmware", 60))
    check("the file's name is said", shows(vm, "Needs edu.bin.", exact=False))
    vm.screendump("needs-firmware")
    pick(vm, window, "edu.bin", row=True)
    check("the administrator is asked, with the file's name", shows(vm, "Install firmware edu.bin?", 30))
    check("and for which device", shows(vm, "For: Test device. Not checked by MeoOS."))
    time.sleep(1)
    vm.screendump("password")
    vm.key("esc")
    check("without the password it is not installed",
          shows(vm, "an administrator did not approve it", 20, exact=False) and vm.sh("test -e /data/firmware/" + NAME)[0] != 0)
    vm.key("esc")
    pick(vm, window, "edu.bin", row=True)
    shows(vm, "Install firmware edu.bin?", 30)
    time.sleep(1)
    vm.type(PASSWORD + "\n")
    check("Restart to finish", shows(vm, "Restart to finish", 40))
    vm.screendump("restart")
    t = vm.out("ls -l /data/firmware/edu")
    check("the file is kept, writable by root only", "-rw-r--r--" in t and "edu.bin" in t, t)
    settle(vm)

    # ---- 3. after the restart ----
    vm.boot(timeout=300)
    check("the driver has its file", "[edu] firmware of 140 bytes" in vm.since(0), vm.since(0))
    t = vm.out("cat /proc/firmware")
    check("it is loaded", "loaded edu %s" % NAME in t, t)
    desktop(vm)
    window = software(vm)
    pick(vm, window, "edu.bin")
    check("a loaded file can be replaced", shows(vm, "Install firmware edu.bin?", 30))
    time.sleep(1)
    vm.type(PASSWORD + "\n")
    check("the new one waits for a restart",
          wait_for(lambda: "added edu %s" % NAME in vm.out("cat /proc/firmware"), 40, what="the replacement"))
    vm.sh("chmod 666 /data/firmware/" + NAME, ok=True)
    settle(vm)
    vm.boot(timeout=300)
    check("a file that others may write is not used", "edu.bin is not used: it must be root's" in vm.since(0), vm.since(0))
    st, t = vm.sh("pkg firmware remove " + NAME, 60)
    check("root removes it", st == 0 and vm.sh("test -e /data/firmware/" + NAME)[0] != 0, t)
    st, t = vm.sh("pkg firmware install " + FILE, 60)
    check("root installs it by its file name", st == 0 and vm.sh("test -e /data/firmware/" + NAME)[0] == 0, t)
finally:
    vm.stop()
print("%d failed" % failures)
sys.exit(1 if failures else 0)
