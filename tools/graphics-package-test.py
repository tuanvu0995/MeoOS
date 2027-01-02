#!/usr/bin/env python3
"""Test of the graphics package on Software's Drivers tab (docs/drivers/missing-drivers.md, "The graphics package") in QEMU,
on amd64.

    make SOC=qemu-pc MODULES=1 IGD=1 IGD_RENDER=1 KEXEC=1 TEST=1 TESTS=1 DRIVER_REPO=/data/drivers BUILD=<dir> all module-tests
    tools/graphics-package-test.py <dir>

QEMU has no Intel GPU. The GPU driver is tests/kmod/fakegpu/flips.c, and the package meo-vulkan that the test
repository (a folder of the machine's own disk) offers is a stand-in whose composer ends with an error: its compute
check fails. This tests how the package is offered, installed, reported and removed, not the GPU desktop. The screen
of the stand-in driver shows nothing, so there are no screenshots: the window is read through the test hooks. No
network, no ports, no sound."""
import os, re, shutil, subprocess, sys, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.abspath(sys.argv[1])
os.environ.update(ARCH="amd64", BUILD=BUILD)
sys.path.insert(0, os.path.join(ROOT, "tests"))
from c3test.vm import Vm, TestFailure, wait_for          # noqa: E402

OUT = os.path.join(BUILD, "graphics-package-test")
SENFS = os.path.join(ROOT, "senfs", "build", "senfs")
KEYS = os.path.join(BUILD, "keys")
ADMIN, PASSWORD = "adam", "c3os-secret"
TITLE = "Intel graphics"
MARK = "/data/system/gpu-desktop.mark"
BEGUN = "the GPU desktop was being started"
FAILED_CHECK = "[gpu-desktop] not started: the compute check failed"
BLOCKED_BY_MARK = "[gpu-desktop] not started: the last start did not get through"
# a composer that ends with an error at once: exit(1), with nothing of a C library
COMPOSER = 'void _start(void) { __asm__("mov $60,%eax; mov $1,%edi; syscall"); __builtin_unreachable(); }\n'
failures = 0


def check(what, ok, detail=""):
    global failures
    print(("ok   " if ok else "FAIL ") + what + ("" if ok else "\n     " + str(detail).strip()[-1500:].replace("\n", "\n     ")), flush=True)
    failures += not ok


def tool(*args):
    subprocess.run([sys.executable, *args], check=True, stdout=subprocess.DEVNULL)


def package():
    """The stand-in meo-vulkan, signed with the vendor's test key."""
    stage = os.path.join(OUT, "stage")
    os.makedirs(os.path.join(stage, "libexec"))
    source, conf, out = (os.path.join(OUT, n) for n in ("composer.c", "meo-vulkan.conf", "meo-vulkan.c3pkg"))
    with open(source, "w") as f:
        f.write(COMPOSER)
    subprocess.run(["x86_64-elf-gcc", "-O2", "-static", "-nostdlib", "-ffreestanding", "-fno-pie", "-no-pie",
                    "-fno-stack-protector", source, "-o", os.path.join(stage, "libexec", "composer")], check=True)
    with open(conf, "w") as f:
        f.write("id = meo-vulkan\nname = %s\nversion = 1.1.1\nshared-library = yes\nabi = 1\n" % TITLE)
    tool(os.path.join(ROOT, "sdk", "tools", "c3pkg.py"), "build", "--key", os.path.join(KEYS, "pkg-test-vendor.key"),
         "--conf", conf, "--files", stage, "--arch", "x86_64", "-o", out)
    return out


def repository(name, serial, made, key="pkg-test-vendor.key", damage=False):
    """A folder with the package (`made`, or none) and its signed list."""
    folder = os.path.join(OUT, name)
    os.makedirs(folder)
    if made:
        shutil.copy(made, os.path.join(folder, "meo-vulkan.c3pkg"))
    tool(os.path.join(ROOT, "tools", "c3repo.py"), "build", folder, "--key", os.path.join(KEYS, key),
         "--name", "MeoOS", "--owner", "MeoOS", "--serial", str(serial))
    if damage:                                      # after the list was made: the file is not the listed one
        with open(os.path.join(folder, "meo-vulkan.c3pkg"), "r+b") as f:
            f.seek(300)
            byte = f.read(1)
            f.seek(300)
            f.write(bytes([byte[0] ^ 1]))
    return folder


def put(vm, source, target):
    """A file, or the files of a folder into the folder `target`, onto the disk of the stopped machine."""
    names = os.listdir(source) if os.path.isdir(source) else [None]
    for name in names:
        tool(os.path.join(ROOT, "tools", "disk-file.py"), "--senfs", SENFS, "put", vm.disk,
             os.path.join(source, name) if name else source, target + "/" + name if name else target)


def stop(vm):
    """Switch off. An installed driver is given up after two starts that did not last 30 s (kernel/module.c)."""
    up = float(vm.out("cat /proc/uptime").split()[0])
    if up < 35:
        time.sleep(35 - up)
    vm.sh("sync", 30)
    vm.stop()


def shows(vm, label, timeout=15.0, exact=True):
    try:
        vm.wait_text(label, exact=exact, timeout=timeout)
        return True
    except TestFailure:
        print("     on screen:", sorted({t.s for t in vm.texts()}))
        return False


def phase(vm):
    m = re.search(r"^phase (\w+)", vm.out("cat /proc/gpudesktop"), re.M)
    return m.group(1) if m else "?"


def rows(vm):
    return vm.sh("pkg driver", 60)[1]


def log(vm):
    return vm.out("dmesg | grep gpu-desktop")


def marked(vm):
    return vm.sh("test -e " + MARK)[0] == 0


def wait_phase(vm, want, timeout=30):
    try:
        wait_for(lambda: phase(vm) == want, timeout, step=1, what="the phase " + want)
        return True
    except TestFailure:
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


def boot(vm, **kwargs):
    vm.boot(timeout=300, **kwargs)
    vm.sh("chmod 755 /data/drivers 2>/dev/null; chmod 644 /data/drivers/* 2>/dev/null; true")


shutil.rmtree(OUT, ignore_errors=True)
os.makedirs(OUT)
subprocess.run(["make", "-s", "-C", os.path.join(ROOT, "senfs"), "tool", "BUILD=build"], check=True)
made = package()
vm = Vm(OUT, kernel=os.path.join(BUILD, "c3os.bin"))
vm.extra_args = ["-device", "edu"]
try:
    vm.boot(fresh_disk=True, timeout=300)
    check("without a GPU driver that has the screen: phase none", phase(vm) == "none", vm.out("cat /proc/gpudesktop"))
    check("and no row", "meo-vulkan" not in rows(vm) and "Graphics" not in rows(vm), rows(vm))
    vm.sh("mkdir -p /data/inbox", ok=True)
    stop(vm)
    put(vm, os.path.join(BUILD, "modules", "test", "fakegpu", "flips.kmod"), "/data/inbox/fakegpu.kmod")
    vm.boot(timeout=300)
    t = vm.sh("module install /data/inbox/fakegpu.kmod", 30)[1]
    check("the stand-in GPU driver is installed", "fakegpu is installed" in t, t)
    stop(vm)

    # ---- 1. no repository ----
    vm.boot(timeout=300)
    check("1: phase package", wait_phase(vm, "package"), vm.out("cat /proc/gpudesktop") + log(vm))
    t = vm.out("cat /proc/gpudesktop")
    check("1: what is needed", re.search(r"^needs meo-vulkan 1049600 2097152", t, re.M), t)
    t = rows(vm)
    check("1: cannot check, with the reason", re.search(r"^unknown\t.*\tcannot read /data/drivers/repo.list", t, re.M), t)
    check("1: never unsupported", "unsupported\t" not in t, t)
    vm.sh("mkdir -p /data/drivers /data/r-third /data/r-old /data/r-damaged /data/r-without /data/r-newer", ok=True)
    stop(vm)
    put(vm, repository("good", 5, made), "/data/drivers")
    put(vm, repository("third", 9, made, key="pkg-test.key"), "/data/r-third")
    put(vm, repository("old", 4, made), "/data/r-old")
    put(vm, repository("damaged", 6, made, damage=True), "/data/r-damaged")
    put(vm, repository("without", 7, None), "/data/r-without")
    put(vm, repository("newer", 8, made), "/data/r-newer")

    # ---- 2 to 4. the list ----
    boot(vm)
    wait_phase(vm, "package")
    t = rows(vm)
    check("2: the package is offered", re.search(r"^graphics\tmeo-vulkan\t1\.1\.1\t\d+\t", t, re.M), t)
    vm.sh("cp -r /data/drivers /data/r-good", ok=True)
    for name, what, why in (("third", "a list signed by another key", "key changed"), ("old", "an older list", "older")):
        vm.sh("cp /data/r-%s/* /data/drivers/" % name, ok=True)
        t = rows(vm)
        check("3: %s is refused" % what, why in t and "graphics\t" not in t and "unsupported\t" not in t, t)
    vm.sh("cp /data/r-damaged/* /data/drivers/", ok=True)
    st, t = vm.sh("pkg driver install meo-vulkan", 60)
    check("3: a file that is not the listed one is refused", st != 0 and "not the one" in t, t)
    check("3: and nothing was installed", "meo-vulkan" not in vm.out("pkg list") and not marked(vm), vm.out("pkg list"))
    vm.sh("rm /data/drivers/*; cp /data/r-without/* /data/drivers/", ok=True)
    t = rows(vm)
    check("4: a list without the package: no row", "meo-vulkan" not in t and "graphics\t" not in t and "unknown\t" not in t, t)
    vm.sh("cp /data/r-newer/* /data/drivers/", ok=True)
    stop(vm)

    # ---- 5 and 6. install through the screen ----
    boot(vm)
    desktop(vm)
    window = software(vm)
    check("5: Driver available", shows(vm, "Driver available", 30))
    vm.click_text("Install", window)
    check("5: the administrator is asked, with the package's name", shows(vm, "Install %s?" % TITLE, 30))
    vm.key("esc")
    check("5: without the password it is not installed", shows(vm, "did not approve", 20, exact=False)
          and "meo-vulkan" not in vm.out("pkg list"))
    vm.key("esc")
    time.sleep(1)
    vm.click_text("Install", window)
    shows(vm, "Install %s?" % TITLE, 30)
    time.sleep(1)
    vm.type(PASSWORD + "\n")
    check("6: Starting", shows(vm, "Starting", 30))
    check("6: then Did not start", shows(vm, "Did not start", 60))
    check("6: and what that means", shows(vm, "The desktop works without it.", exact=False))
    check("6: phase blocked, why", phase(vm) == "blocked" and "why the compute check failed" in vm.out("cat /proc/gpudesktop"),
          vm.out("cat /proc/gpudesktop") + log(vm))
    check("6: it was tried", FAILED_CHECK in log(vm), log(vm))
    check("6: the mark names the version", "meo-vulkan 1049601" in vm.out("cat " + MARK), vm.out("cat " + MARK))
    vm.click_text("Installed", window)
    check("6: the desktop still takes clicks", shows(vm, "apps", 20, exact=False))
    stop(vm)

    # ---- 7 and 8. after a restart; removing ----
    boot(vm)
    check("7: still blocked", wait_phase(vm, "blocked"), log(vm))
    time.sleep(12)
    t = log(vm)
    check("7: no new try", BLOCKED_BY_MARK in t and FAILED_CHECK not in t, t)
    desktop(vm)
    window = software(vm)
    check("7: Did not start", shows(vm, "Did not start", 30))
    vm.click_text("Remove", window)
    if shows(vm, "Remove %s?" % TITLE, 20):
        time.sleep(1)
        vm.type(PASSWORD + "\n")
    check("8: offered again", shows(vm, "Driver available", 60))
    check("8: phase package, the mark is gone", phase(vm) == "package" and not marked(vm), log(vm))

    # ---- 9. which marks count ----
    for what, second, counts in (("a mark without a version", "", True),
                                 ("a mark of this version", "meo-vulkan 1049601", True),
                                 ("a mark of another version", "meo-vulkan 1049600", False)):
        st, t = vm.sh("pkg driver install meo-vulkan", 60)
        if st and "installed" not in t and "meo-vulkan" not in vm.out("pkg list"):
            check("9: installed from the console", False, t)
        wait_phase(vm, "blocked", 40)
        vm.sh("printf '%%s\\n%%s\\n' '%s' '%s' > %s" % (BEGUN, second, MARK), ok=True)
        if not counts:              # the service, which looks every few seconds, tries the start now
            try:
                wait_for(lambda: FAILED_CHECK in log(vm), 30, step=1, what="a new try")
            except TestFailure:
                pass
            check("9: %s does not hold the start back" % what, FAILED_CHECK in log(vm), log(vm))
            continue
        stop(vm)
        boot(vm)
        wait_phase(vm, "blocked", 40)
        time.sleep(8)
        t = log(vm)
        check("9: %s holds the start back" % what, BLOCKED_BY_MARK in t and FAILED_CHECK not in t, t)

    # ---- 10 and 11. turned off; who may read it ----
    t = vm.sh("sandbox install awk demo Demo", 60)[1]
    check("11: an app is installed", "cannot" not in t and "refused" not in t, t)
    t = vm.sh("demo '{ print }' /proc/gpudesktop")[1]
    check("11: an installed app does not read /proc/gpudesktop", "phase" not in t and "enied" in t, t)
    vm.sh("settings set ui.gpu_desktop 0", ok=True)
    stop(vm)
    boot(vm)
    check("10: turned off: phase off", wait_phase(vm, "off"), vm.out("cat /proc/gpudesktop"))
    t = rows(vm)
    check("10: and no row", "meo-vulkan" not in t and "graphics\t" not in t, t)
finally:
    vm.stop()
    if os.path.exists(vm.disk):
        os.remove(vm.disk)
print("%d failed" % failures)
sys.exit(1 if failures else 0)
