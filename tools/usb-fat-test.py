#!/usr/bin/env python3
"""Test of reading a FAT32 USB stick and installing a driver from it (docs/system/filesystem.md "FAT32 volumes",
docs/drivers/missing-drivers.md) in QEMU, on amd64.

    make SOC=qemu-pc MODULES=1 TEST=1 TESTS=1 BUILD=<dir> all module-tests
    tools/usb-fat-test.py <dir>

The machine has a network card MeoOS has no driver for (RTL8139). A FAT32 stick with the stand-in driver is
plugged in, mounted from Files, read, refused every change, and the driver installed from it with "module
install"; after a restart it has its device. Screenshots are written to <dir>/usb-fat-test. No network, no sound."""
import hashlib, os, re, sys, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tests"))
os.environ["ARCH"] = "amd64"
from c3test.vm import Vm, TestFailure, wait_for          # noqa: E402
sys.path.insert(0, os.path.join(ROOT, "tools"))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'sdk', 'tools'))   # the SDK's tools
import c3sign, fatimg, kmod                             # noqa: E402

BUILD = os.path.abspath(sys.argv[1])
OUT = os.path.join(BUILD, "usb-fat-test")
AT = "/volumes/DRIVERS"
ROW_MARK_X, SIDEBAR_Y = 136, 60
failures = 0


def check(what, ok, detail=""):
    global failures
    print(("ok   " if ok else "FAIL ") + what + ("" if ok else "\n     " + str(detail).strip()[-1500:].replace("\n", "\n     ")), flush=True)
    failures += not ok


def row(vm, window, label):
    """The sidebar's row of a drive in Files. Before a mount it has the drive's model: MBR names no partition."""
    def find():
        found = [t for t in vm.texts() if t.pid == window.pid and label in t.s and t.x < window.x + ROW_MARK_X
                 and t.y > window.y + SIDEBAR_Y]
        return found[0] if found else None
    return wait_for(find, 20, what="a row %r in the sidebar" % label)


def digest(vm, path):
    found = re.search(r"\b[0-9a-f]{64}\b", vm.sh('sha256sum "%s"' % path, timeout=120)[1])
    return found.group(0) if found else None


os.makedirs(OUT, exist_ok=True)
with open(os.path.join(BUILD, "modules", "test", "edu", "rtl8139.kmod"), "rb") as f:
    driver = f.read()
# the same module signed by a key the image does not trust
body = driver[:-64]
stranger = body + c3sign.sign(os.urandom(32), kmod.PURPOSE + hashlib.sha256(body).digest())
big = os.urandom(3 * 1024 * 1024 + 123)
note = "Ghi chú tiếng Việt\n".encode()
stick = os.path.join(OUT, "stick.img")
fatimg.image(stick, "DRIVERS", {"rtl8139.kmod": driver, "stranger.kmod": stranger, "a large file.bin": big,
                                "Trình điều khiển": {"ghi chú.txt": note}})
before = hashlib.sha256(open(stick, "rb").read()).hexdigest()

vm = Vm(OUT, kernel=os.path.join(BUILD, "c3os.bin"))
vm.extra_args = ["-device", "nec-usb-xhci,id=xhci", "-device", "rtl8139"]
try:
    vm.boot(fresh_disk=True, timeout=300)
    window = vm.launch("explorer /root", "Files", timeout=60)
    vm.wait_text("Places", window, timeout=40)
    vm.qmp_cmd("blockdev-add", **{"driver": "raw", "node-name": "stick", "file": {"driver": "file", "filename": stick}})
    vm.qmp_cmd("device_add", driver="usb-storage", drive="stick", bus="xhci.0", id="usb", removable=True)
    vm.click(*row(vm, window, "QEMU").center)
    wait_for(lambda: vm.sh("test -e %s/rtl8139.kmod" % AT)[0] == 0, 40, step=1, what="the stick's volume")
    check("a click in Files mounts the stick under its label", True)
    vm.wait_text("rtl8139.kmod", window, timeout=30)
    vm.screendump("files")

    listing = vm.out("ls -l %s" % AT)
    check("long names are listed", all(n in listing for n in ("rtl8139.kmod", "a large file.bin", "Trình điều khiển")), listing)
    check("names match in either case", vm.sh('test -e "%s/RTL8139.KMOD"' % AT)[0] == 0)
    t = vm.out('cat "%s/Trình điều khiển/ghi chú.txt"' % AT)
    check("a folder and a file with Vietnamese names", "Ghi chú tiếng Việt" in t, t)
    started = time.time()
    check("3 MB are read as they are", digest(vm, AT + "/a large file.bin") == hashlib.sha256(big).hexdigest())
    print("     %.1f s for the large file" % (time.time() - started))

    for what, command in (("create", "touch %s/new"), ("write", "cp /etc/passwd %s/rtl8139.kmod"),
                          ("remove", "rm %s/rtl8139.kmod"), ("make a folder", "mkdir %s/d"),
                          ("rename", "mv %s/rtl8139.kmod %s/x.kmod"), ("change the mode", "chmod 777 %s/rtl8139.kmod")):
        status, t = vm.sh(command.replace("%s", AT))
        check("nobody can %s there, root included" % what, status != 0, t)
    t = vm.sh("module install %s/stranger.kmod" % AT, timeout=60)[1]
    check("a driver with another signer is refused", "is installed" not in t and "sign" in t, t)
    t = vm.sh("module install %s/rtl8139.kmod" % AT, timeout=60)[1]
    check("the signed driver is installed from the stick", "rtl8139 is installed" in t, t)

    mounted = row(vm, window, "DRIVERS")
    vm.click(window.x + ROW_MARK_X, mounted.center[1])          # the row's eject mark
    wait_for(lambda: vm.sh("test -e %s" % AT)[0] != 0, 30, step=1, what="the volume to go")
    check("it is ejected from Files", True)
    vm.sh("sync", 30)
    mark = vm.mark()
    vm.send("reboot\r")
    vm.expect(r"meoos login: ", 300, mark=mark, what="the login prompt after the restart")
    check("after the restart the driver has its device", "[rtl8139] this driver has the device" in vm.since(mark), vm.since(mark))
    vm.login()
    t = vm.out("cat /proc/modules")
    check("it is started, without the stick's volume being mounted", re.search(r"^rtl8139 \d+ started", t, re.M), t)
finally:
    vm.stop()
check("the stick did not change by one byte", hashlib.sha256(open(stick, "rb").read()).hexdigest() == before)
print("%d failed" % failures)
sys.exit(1 if failures else 0)
