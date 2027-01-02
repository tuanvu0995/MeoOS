#!/usr/bin/env python3
"""Test the GPU composer's role in QEMU with Venus (docs/graphics/gpu-compositor.md, "Who may compose").

    make BUILD=<build> COMPOSER_TEST_NOFLIP=1 && make -C senfs tool
    tools/venus/composer-test.py <build> --tree <tree> --sysroot <dir> --qemu <qemu with Venus>

The kernel is a regular one but for COMPOSER_TEST_NOFLIP=1: virtio-gpu has no page flips. Its package keys are the
throwaway test keys of <build>. --tree, --sysroot and the environment for Venus are those of pkg-test.py; QEMU opens
a window. Uses its own disk in <build>/composer-test and stops only the QEMU processes it started.

The package is installed, updated, replaced by one whose composer is composer-probe.c, which says what the role
may open and start, and removed; an app runs the same probe without the role."""
import argparse, importlib.util, os, re, shutil, subprocess, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(ROOT, "tools"))
sys.path.insert(0, HERE)
import guiperf as gp  # noqa: E402
import package as pk  # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'sdk', 'tools'))   # the SDK's tools
import c3pkg  # noqa: E402

SENFS = os.path.join(ROOT, "senfs", "build", "senfs")
COMPOSER = "/data/apps/meo-vulkan/libexec/composer"
results = []


def check(ok, what, detail=""):
    results.append(bool(ok))
    print("%s  %s" % ("PASS" if ok else "FAIL", what), flush=True)
    if not ok and detail:
        print("      " + detail.strip().replace("\n", "\n      "), flush=True)


def make_packages(args, out):
    keys = os.path.join(args.build, "keys")
    made = os.path.join(out, "packages")
    subprocess.run([sys.executable, "-I", os.path.join(HERE, "package.py"), "--tree", args.tree, "--sysroot",
                    args.sysroot, "--keys", keys, "--out", made], check=True, stdout=subprocess.DEVNULL)
    work = os.path.join(made, "work")
    pk.use_rustup()
    cross = pk.Cross(os.path.abspath(args.sysroot), os.path.join(work, "probe-obj"))
    probe = os.path.join(work, "probe.elf")
    cross.program(probe, [cross.compile(os.path.join(HERE, "composer-probe.c"), "probe")])
    stage = os.path.join(work, "probe-library")
    shutil.rmtree(stage, ignore_errors=True)
    shutil.copytree(os.path.join(work, "meo-vulkan"), stage)
    shutil.copyfile(probe, os.path.join(stage, "libexec/composer"))
    vendor, third = (os.path.join(keys, k) for k in ("pkg-test-vendor.key", "pkg-test.key"))
    other = os.path.join(work, "other.key")
    if not os.path.exists(other):
        c3pkg.cmd_keygen(other)
    conf = pk.write(os.path.join(work, "probe-library.conf"), "id = meo-vulkan\nname = Vulkan\nversion = 1.3.0\n"
                    "shared-library = yes\nabi = 1\n")
    pk.package(os.path.join(made, "probe.c3pkg"), vendor, conf, files=stage)
    pk.package(os.path.join(made, "otherkey.c3pkg"), other, os.path.join(work, "meo-vulkan.conf"),
               files=os.path.join(work, "meo-vulkan"))
    conf = pk.write(os.path.join(work, "probeapp.conf"), "id = probeapp\nname = Probe\nversion = 1.0.0\n"
                    "permissions = gpu\ndepends = meo-vulkan:1\ncommand-line = yes\n")
    pk.package(os.path.join(made, "probeapp.c3pkg"), third, conf, elf=probe)
    return {"good": "meo-vulkan.c3pkg", "third": "third-party/meo-vulkan.c3pkg", "newer": "newer/meo-vulkan.c3pkg",
            "vktest": "vktest.c3pkg", "probe": "probe.c3pkg", "otherkey": "otherkey.c3pkg",
            "probeapp": "probeapp.c3pkg"}, made


def boot(args, disk, out, tag):
    vm = gp.VM(os.path.join(args.build, "c3os.elf"), disk, out, None, tag)
    try:
        vm.login()
    except BaseException:
        vm.quit()
        raise
    return vm


def status(vm):
    m = re.search(r"composer: (composing|none)[^\r\n]*", vm.sh("composer status"))
    return m.group(0) if m else ""


def wait_status(vm, word, timeout=60):
    end = time.time() + timeout
    while time.time() < end:
        for i in range(6):                  # the pointer moves: there are frames to compose
            vm.move(200 + 60 * i, 300)
        s = status(vm)
        if word in s:
            return s
        time.sleep(1)
    return status(vm)


def frames(text):
    m = re.search(r"(\d+) frames, (\d+) failures", text)
    return (int(m.group(1)), int(m.group(2))) if m else (0, -1)


def composes(vm, what):
    wait_status(vm, "composing")
    for i in range(40):
        vm.move(100 + 10 * i, 200 + 5 * i)
        time.sleep(0.05)
    s = status(vm)
    n, failed = frames(s)
    check("composing" in s and n > 0 and failed == 0, "%s: %s" % (what, s), vm.sh("cat /var/log/composer.log") + vm.sh("dmesg | tail -15"))


def phase(vm, want, what):
    said = vm.sh("cat /proc/gpudesktop")
    check(re.search(r"^phase %s\r?$" % want, said, re.M), "%s: phase %s" % (what, want), said)


def composer_row(vm):
    lines = vm.sh("cat /proc/procs").splitlines()
    head = next(l.split() for l in lines if "RSS_KB" in l)
    for l in lines:
        r = l.split()
        if len(r) == len(head) and r[head.index("APP_ID")] == "meo-vulkan":
            return dict(zip(head, r))
    return None


def pkg(vm, command, ok=True, what=""):
    text = vm.sh("pkg %s; echo @@$?@@" % command, 180)
    check(("@@0@@" in text) == ok, what or "pkg " + command, text)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("build")
    ap.add_argument("--tree", required=True)
    ap.add_argument("--sysroot", required=True)
    ap.add_argument("--qemu", default="qemu-system-aarch64")
    args = ap.parse_args()
    args.build = os.path.abspath(args.build)
    out = os.path.join(args.build, "composer-test")
    os.makedirs(out, exist_ok=True)
    packages, made = make_packages(args, out)
    gp.QEMU, gp.CPU, gp.MEMORY = args.qemu, ["-accel", "hvf", "-cpu", "host"], "1G"
    gp.SCREEN, gp.DISPLAY = "virtio-gpu-gl-pci,hostmem=256M,blob=true,venus=true", "cocoa,gl=es"
    os.environ.setdefault("QEMU_SMP", "4")
    disk = os.path.join(out, "disk.img")
    if os.path.exists(disk):
        os.remove(disk)                     # the test's own image of the last run
    with open(disk, "wb") as f:
        f.truncate(256 << 20)
    vm = boot(args, disk, out, "format")
    vm.sh("sync")
    time.sleep(1)
    vm.quit()
    for name, source in packages.items():
        subprocess.run([SENFS, "put", "--parents", disk, os.path.join(made, source), "/data/in/%s.c3pkg" % name],
                       check=True, stdout=subprocess.DEVNULL)

    vm = boot(args, disk, out, "run")
    try:
        vm.sh("settings set ui.gpu_desktop 1; service start gpudesktop")
        time.sleep(7)
        log = vm.sh("dmesg | grep gpu-desktop")
        check("not installed" in log and "none" in status(vm), "without the package: the CPU desktop, and why", log)
        phase(vm, "package", "without the package")
        pkg(vm, "install /data/in/third.c3pkg", False, "a meo-vulkan signed by a third party is refused")
        pkg(vm, "install /data/in/otherkey.c3pkg", False, "a meo-vulkan signed by an unknown key is refused")
        pkg(vm, "install /data/in/good.c3pkg", what="the package is installed")
        composes(vm, "the service picks it up")
        phase(vm, "on", "while it composes")
        row = composer_row(vm)
        check(row and row["UID"] == "90", "it runs as uid 90 under the library's id", str(row))

        said = vm.sh(COMPOSER + "; echo @@$?@@", 30)
        check("@@0@@" not in said, "the composer's file started by hand is refused", said)
        vm.sh("cp %s /data/byhand; chmod 755 /data/byhand" % COMPOSER)
        said = vm.sh("/data/byhand; echo @@$?@@", 30)
        check("@@0@@" not in said, "a copy of it run by a root shell gets no /dev/compose", said)
        check("composing" in status(vm), "and the composer goes on", status(vm))

        vm.sh("kill " + composer_row(vm)["PID"])
        s = status(vm)
        check("none" in s, "killed: the CPU desktop takes over", s)
        composes(vm, "and it is started once more")
        before = composer_row(vm)["SERIAL"]
        pkg(vm, "install /data/in/newer.c3pkg", what="the package is updated while it composes")
        composes(vm, "the new composer takes over")
        row = composer_row(vm)
        check(row and row["SERIAL"] != before, "it is another process", "%s %s" % (before, row))

        pkg(vm, "install /data/in/vktest.c3pkg", what="another package, for the probe to try")
        pkg(vm, "install /data/in/probe.c3pkg", what="the probe takes the composer's place")
        end = time.time() + 40
        log = ""
        while "probe[composer] done" not in log and time.time() < end:
            time.sleep(2)
            log = vm.sh("cat /var/log/composer.log")
        seen = dict(re.findall(r"probe\[composer\] ([\w-]+): ([^\r\n]+)", log))
        want = {"uid": "90", "passwd": "EACCES", "preload": "EACCES", "other-package": "EACCES", "own-package": "ok",
                "own-package-write": "EACCES", "new-file": "EACCES", "gpu": "ok", "compose": "ok",
                "vfork": "EPERM", "fork": "EPERM", "spawn": "EPERM", "exec": "EPERM"}
        for key, value in want.items():
            check(seen.get(key) == value, "with the role, %s: %s" % (key, seen.get(key)), log)

        pkg(vm, "install /data/in/probeapp.c3pkg", what="an app that needs the library")
        vm.sh("sandbox allow probeapp gpu")
        said = vm.sh("probeapp; sleep 4", 60)
        seen = dict(re.findall(r"probe\[app\] ([\w-]+): ([^\r\n]+)", said))
        check(seen.get("compose") in ("EPERM", "EACCES"), "an app gets no /dev/compose: %s" % seen.get("compose"), said)
        seen = dict(re.findall(r"probe\[child\] ([\w-]+): ([^\r\n]+)", said))
        check(seen.get("compose") in ("EPERM", "EACCES"),
              "nor the library's composer run as the app's helper: %s" % seen.get("compose"), said)

        pkg(vm, "remove probeapp")
        pkg(vm, "remove vktest")
        if "meo-vulkan" in vm.sh("pkg list"):
            pkg(vm, "remove meo-vulkan", what="the package is removed")
        time.sleep(7)
        check("none" in status(vm) and not composer_row(vm), "removed: the CPU desktop, and no composer", status(vm))
        phase(vm, "package", "removed")
        check("@@1@@" in vm.sh("test -e /data/system/gpu-desktop.mark; echo @@$?@@"), "removed: no mark is left")
        pkg(vm, "install /data/in/good.c3pkg", what="installed again")
        composes(vm, "and composing again")
        vm.sh("sync")                       # the mark is still there: the power goes before the start has proved itself
    finally:
        vm.quit()

    vm = boot(args, disk, out, "mark")
    try:
        time.sleep(8)
        log = vm.sh("dmesg | grep gpu-desktop")
        check("did not get through" in log and "none" in status(vm), "after a cut start nothing is tried", log)
        phase(vm, "blocked", "after a cut start")
        vm.sh("rm /data/system/gpu-desktop.mark")
        composes(vm, "without the mark it composes")
        time.sleep(65)
        check("[gpu-desktop] on" in vm.sh("dmesg | grep gpu-desktop"), "a minute of frames clears the mark",
              vm.sh("dmesg | grep gpu-desktop"))
        vm.sh("sync")
    finally:
        vm.quit()

    vm = boot(args, disk, out, "boot")
    try:
        composes(vm, "it starts at boot")
        vm.sh("settings set ui.gpu_desktop 0")
        time.sleep(3)
        check("none" in status(vm) and not composer_row(vm), "turned off: the CPU desktop", status(vm))
        phase(vm, "off", "turned off")
    finally:
        vm.quit()
    print("\n%d of %d checks passed" % (sum(results), len(results)))
    return 0 if all(results) else 1


if __name__ == "__main__":
    sys.exit(main())
