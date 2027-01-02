#!/usr/bin/env python3
"""The service gpudesktop waits for the screen of a GPU driver module (docs/graphics/gpu-compositor.md, "At boot"), in QEMU.

    make SOC=qemu-pc MODULES=1 IGD=1 IGD_RENDER=1 KEXEC=1 TESTS=1 BUILD=<dir> all module-tests
    tools/gpudesktop-order-test.py <dir>

QEMU has no Intel GPU. The driver is tests/kmod/fakegpu/late.c, whose screen takes 5 s to open. There is no
composer on the disk: the service is right when it gets as far as asking for the package. This tests the order of
the start, not the GPU desktop."""
import os, re, subprocess, sys

ROOT = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
build = os.path.abspath(sys.argv[1])
os.environ.update(ARCH="amd64", BUILD=build)
sys.path.insert(0, os.path.join(ROOT, "tests"))
from c3test.vm import Vm  # noqa: E402

NO_GPU = "[gpu-desktop] not started: no Intel GPU was taken"
NO_PACKAGE = "[gpu-desktop] not started: the package meo-vulkan is not installed"
OPEN = "[fakegpu] the screen is open"
senfs = os.path.join(ROOT, "senfs", "build", "senfs")
subprocess.run(["make", "-s", "-C", os.path.join(ROOT, "senfs"), "tool", "BUILD=build"], check=True)
failed = 0


def check(name, ok, detail=""):
    global failed
    more = "" if ok else "\n     " + detail.strip()[-3000:].replace("\n", "\n     ")
    print(("ok   " if ok else "FAIL ") + name + more, flush=True)
    failed += not ok


def start_log():
    """The kernel log of a clean restart. An installed driver is given up after two starts that did not last 30 s
    (kernel/module.c), so every start lasts longer."""
    vm.reboot(timeout=180)
    vm.sh("sleep 35", 60)
    return vm.sh("dmesg | grep -E 'gpu-desktop|fakegpu|.gui.'", 30)[1]


vm = Vm(os.path.join(build, "gpudesktop-order"))
vm.extra_args = ["-device", "edu", "-smp", "2"]
try:
    vm.boot(fresh_disk=True, timeout=180)
    vm.sh("settings set ui.gpu_desktop 1", 30)
    vm.sh("mkdir -p /data/inbox")
    t = start_log()
    check("without a driver with a screen the service says so and ends", NO_GPU in t, t)

    vm.sh("sync", 30)
    vm.stop()
    subprocess.run([sys.executable, os.path.join(ROOT, "tools", "disk-file.py"), "--senfs", senfs, "put", vm.disk,
                    os.path.join(build, "modules", "test", "fakegpu", "late.kmod"), "/data/inbox/fakegpu.kmod"],
                   check=True, stdout=subprocess.DEVNULL)
    vm.boot(timeout=180)
    t = vm.sh("module install /data/inbox/fakegpu.kmod", 30)[1]
    check("the driver is installed", "fakegpu is installed" in t, t)
    for n in (1, 2, 3):
        t = start_log()
        check("start %d: the driver's screen is the desktop's" % n, OPEN in t and re.search(r"\[gui\].*fakegpu", t), t)
        check("start %d: the service does not give up before that" % n, NO_GPU not in t, t)
        check("start %d: it goes on once the screen is open" % n, -1 < t.find(OPEN) < t.find(NO_PACKAGE), t)
    vm.sh("settings set ui.gpu_desktop 0", 30)
    t = start_log()
    check("with the setting off it does nothing", OPEN in t and "[gpu-desktop]" not in t, t)
finally:
    vm.stop()
    if os.path.exists(vm.disk):
        os.remove(vm.disk)
print("%d failed" % failed)
sys.exit(1 if failed else 0)
