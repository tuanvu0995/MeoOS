#!/usr/bin/env python3
"""A GPU driver module that faults while programs use it (docs/drivers/gpu-driver-module.md, "Giving the GPU up"), in QEMU.

    make SOC=qemu-pc MODULES=1 IGD=1 IGD_RENDER=1 KEXEC=1 TESTS=1 BUILD=<dir> all module-tests
    tools/gpu-lost-test.py <dir>

QEMU has no Intel GPU. The driver is tests/kmod/fakegpu: a task of it plays the device and goes on writing to memory
after the fault. The program is user/tests/gpulosttest.c. This tests the kernel's side, not the Intel driver."""
import os, re, subprocess, sys

ROOT = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
build = os.path.abspath(sys.argv[1])
os.environ.update(ARCH="amd64", BUILD=build)
sys.path.insert(0, os.path.join(ROOT, "tests"))
from c3test.vm import Vm  # noqa: E402

senfs = os.path.join(ROOT, "senfs", "build", "senfs")
subprocess.run(["make", "-s", "-C", os.path.join(ROOT, "senfs"), "tool", "BUILD=build"], check=True)
failed = 0


def check(name, ok, detail=""):
    global failed
    more = "" if ok else "\n     " + detail.strip()[-3000:].replace("\n", "\n     ")
    print(("ok   " if ok else "FAIL ") + name + more, flush=True)
    failed += not ok


def put_driver():
    vm.stop()
    subprocess.run([sys.executable, os.path.join(ROOT, "tools", "disk-file.py"), "--senfs", senfs, "put", vm.disk,
                    os.path.join(build, "modules", "test", "fakegpu", "works.kmod"), "/data/inbox/fakegpu.kmod"],
                   check=True, stdout=subprocess.DEVNULL)
    vm.boot(timeout=180)


def install():
    t = vm.sh("module install /data/inbox/fakegpu.kmod", 30)[1]
    check("the driver is installed", "fakegpu is installed" in t, t)
    vm.sh("sync", 30)
    vm.boot(timeout=180)
    t = vm.sh("module")[1]
    check("the driver is loaded for its device", re.search(r"^fakegpu .*started", t, re.M) is not None, t)


def lose(how):
    mark = vm.mark()
    status, t = vm.sh("gpulosttest" + how, 90)
    print(re.sub(r"(?m)^", "     ", "\n".join(re.findall(r"^  (?:ok|FAIL).*", t, re.M))))
    check("every check of the program", status == 0 and "gpulosttest: all passed" in t, t)
    check("it was the driver that faulted", "[fakegpu] this driver faults" in vm.since(mark), vm.since(mark))
    t = vm.sh("module")[1]
    check("the list says so", re.search(r"^fakegpu .*faulted", t, re.M) is not None, t)
    t = vm.sh("kexec /data/inbox/none " + "0" * 64)[1]
    check("kexec is refused", "the GPU may still use memory" in t, t)

    # every program that used the GPU has ended; now somebody else takes most of the memory
    t = vm.sh("gpulosttest fill", 120)[1]
    check("other programs get memory", "MB written" in t, t)
    vm.sh("sleep 2", 20)
    t = vm.since(mark)
    check("the page the driver gave back in time is used again (else the next check is blind)",
          "the page given back has a new owner" in t, t)
    check("no page the device still writes to belongs to anybody else", "belongs to somebody else now" not in t, t)
    check("no buffer was freed", "a buffer is freed" not in t, t)
    vm.move(100, 100)
    before = vm.screendump("before").rgb
    vm.move(500, 400)
    vm.sh("sleep 1")
    check("the desktop still draws: the pointer moves on the screen", vm.screendump("after").rgb != before)
    vm.sh("sync", 30)
    vm.boot(timeout=180)
    t = vm.sh("module")[1]
    check("the next start does not use the driver", re.search(r"^fakegpu +not loaded", t, re.M) is not None, t)


vm = Vm(os.path.join(build, "gpu-lost"))
vm.extra_args = ["-device", "edu", "-smp", "2"]
try:
    vm.boot(fresh_disk=True, timeout=180)
    status, t = vm.sh("gpulosttest", 30)
    check("without a GPU driver the program has no device", status != 0, t)
    vm.sh("mkdir -p /data/inbox")
    vm.sh("sync", 30)
    put_driver()
    install()
    lose("")
    print("a driver that faults inside mmap(), with the locks of the GPU core held:")
    vm.sh("module remove fakegpu", 30)
    install()
    lose(" map")
finally:
    vm.stop()
    if os.path.exists(vm.disk):
        os.remove(vm.disk)
print("%d failed" % failed)
sys.exit(1 if failed else 0)
