#!/usr/bin/env python3
"""Windows that show GPU buffers (docs/graphics/gpu-window-buffers.md), in QEMU without a GPU.

    make SOC=qemu-pc MODULES=1 IGD=1 IGD_RENDER=1 KEXEC=1 TESTS=1 TEST=1 BUILD=<dir> all module-tests
    tools/gpu-window-test.py <dir>

The driver is tests/kmod/fakegpu/share.c, the program user/tests/gpuwintest.c. Every step is looked at on the screen,
with the kernel drawing (it copies out of the buffers), with the composer of user/tests/composetest.c (it reads them
where they are), and with that composer and a screen that flips to its pictures."""
import os, re, subprocess, sys, time

ROOT = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
build = os.path.abspath(sys.argv[1])
os.environ.update(ARCH="amd64", BUILD=build)
sys.path.insert(0, os.path.join(ROOT, "tests"))
from c3test.vm import Vm  # noqa: E402

senfs = os.path.join(ROOT, "senfs", "build", "senfs")
subprocess.run(["make", "-s", "-C", os.path.join(ROOT, "senfs"), "tool", "BUILD=build"], check=True)
failed = 0

RED, GREEN, BLUE, YELLOW, BLACK, GREY, WHITE = (0xc02020, 0x20a040, 0x2040c0, 0xd0b020, 0x101010, 0x707070, 0xffffff)
# step: points of the window's content and their colours
STEPS = {
    1: [((200, 150), RED), ((45, 55), RED)],
    2: [((200, 150), GREEN), ((20, 20), RED), ((120, 120), RED), ((99, 120), GREEN), ((150, 120), GREEN),
        ((120, 99), GREEN), ((120, 140), GREEN), ((42, 52), WHITE), ((39, 52), RED), ((359, 249), GREEN), ((360, 249), RED),
        ((359, 250), RED)],
    3: [((200, 150), GREEN), ((120, 120), RED)],
    4: [((200, 150), BLUE), ((120, 120), BLUE), ((20, 20), RED)],
    5: [((200, 150), BLUE), ((120, 120), BLUE)],
    6: [((300, 200), YELLOW), ((100, 110), BLACK), ((179, 139), BLACK), ((180, 140), YELLOW), ((45, 100), RED),
        ((62, 82), WHITE), ((379, 279), YELLOW)],
    7: [((300, 200), YELLOW), ((45, 100), RED)],
    8: [((200, 150), GREY), ((430, 310), GREY)],
}


def check(name, ok, detail=""):
    global failed
    more = "" if ok else "\n     " + detail.strip()[-3000:].replace("\n", "\n     ")
    print(("ok   " if ok else "FAIL ") + name + more, flush=True)
    failed += not ok


def put_driver():
    vm.stop()
    subprocess.run([sys.executable, os.path.join(ROOT, "tools", "disk-file.py"), "--senfs", senfs, "put", vm.disk,
                    os.path.join(build, "modules", "test", "fakegpu", "share.kmod"), "/data/inbox/fakegpu.kmod"],
                   check=True, stdout=subprocess.DEVNULL)
    vm.boot(timeout=180)


def look(step):
    """What is wrong with the picture of this step, after at most 4 s"""
    wrong = []
    for _ in range(8):
        w = vm.window("gpuwintest")
        shot = vm.screendump()
        wrong = []
        for (x, y), rgb in STEPS[step]:
            got = shot.px(w.x + x, w.y + w.top + y)
            want = (rgb >> 16, rgb >> 8 & 255, rgb & 255)
            if got != want:
                wrong.append("at %d,%d: %02x%02x%02x, not %06x" % ((x, y) + got + (rgb,)))
        if not wrong:
            break
        time.sleep(0.5)
    if wrong:
        vm.screendump("gpuwin-step%d" % step)
    return wrong


def lock():
    """The lock screen shows nothing of the picture, and the composer has let go of its buffer"""
    vm.sh("session lock")
    vm.sh("sleep 1", 20)
    shot = vm.screendump()
    left = sum(shot.px(x, y) == (0x20, 0x40, 0xc0) for y in range(0, shot.h, 2) for x in range(0, shot.w, 2))
    check("the lock screen shows nothing of it", left == 0, "%d pixels" % left)
    t = vm.sh("composer status")[1]
    check("no composer holds its buffer meanwhile", "GPU buffers" not in t or "0 now" in t, t)
    vm.type("unlock-me")
    vm.key("ret")
    for _ in range(10):
        vm.sh("sleep 1", 20)
        t = vm.sh("session")[1]
        if "locked" not in t:
            break
    check("the screen is unlocked", "locked" not in t, t)


def steps(how):
    print(how + ":")
    vm.sh("rm -f " + " ".join("/tmp/gpuwin.%d" % i for i in range(10)))
    before = vm.sh("dmesg")[1].count("[fakegpu] a buffer of 67 pages is freed")
    mark = vm.mark()
    vm.sh("gpuwintest &")
    for i in STEPS:
        vm.expect(r"gpuwintest: step %d" % i, 60, mark=mark)
        wrong = look(i)
        check("step %d looks right" % i, not wrong, "\n".join(wrong))
        if i == 4:
            lock()
            wrong = look(i)
            check("and again once the screen is unlocked", not wrong, "\n".join(wrong))
        vm.sh("touch /tmp/gpuwin.%d" % i)
    vm.expect(r"gpuwintest: (all passed|FAILED)", 60, mark=mark)
    t = vm.since(mark)
    bad = re.findall(r"^ *FAIL.*", t, re.M)
    check("every check of the program", "gpuwintest: all passed" in t and not bad, "\n".join(bad))
    # the last buffer is freed once its work, which the window did not wait for, has ended
    vm.sh("sleep 5", 20)
    freed = vm.sh("dmesg")[1].count("[fakegpu] a buffer of 67 pages is freed") - before
    check("every buffer of the program is freed when it has ended", freed == 3, "%d freed" % freed)


def swaps():
    """A window of the CPU that swaps its two buffers: the composer keeps both mapped, it does not map one per frame,
    and a buffer it is done with can be unmapped"""
    mark = vm.mark()
    status, t = vm.sh("gpuwintest flip", 60)
    check("a window swaps two buffers of its own", status == 0, t)
    vm.sh("sleep 1", 20)
    bad = re.findall(r"composetest: .*window buffer.*", vm.since(mark))
    check("the composer maps each once and unmaps it", not bad, "\n".join(bad))


def compose():
    vm.sh("composer reset")
    vm.sh("composetest run 900 &")
    vm.sh("sleep 2", 20)
    t = vm.sh("composer status")[1]
    check("a composer draws the screen", ": composing" in t, t)


vm = Vm(os.path.join(build, "gpu-window"))
vm.extra_args = ["-device", "edu", "-smp", "2"]
try:
    vm.boot(fresh_disk=True, timeout=180)
    vm.sh("rm -f /tmp/gpuwin.0; touch /tmp/gpuwin.0")
    status, t = vm.sh("gpuwintest none", 30)
    check("without a GPU driver a window refuses buffers", status == 0, t)
    vm.sh("mkdir -p /data/inbox")
    vm.sh("sync", 30)
    put_driver()
    t = vm.sh("module install /data/inbox/fakegpu.kmod", 30)[1]
    check("the driver is installed", "fakegpu is installed" in t, t)
    vm.sh("sync", 30)
    vm.boot(timeout=180)
    vm.send("passwd %s\r" % vm.desktop_user)
    for prompt in ("New password: ", "Retype new password: ", "updated successfully"):
        vm.expect(prompt, 40)
        if prompt.endswith(" "):
            vm.send("unlock-me\r")
    steps("the kernel draws")
    compose()
    steps("the composer draws")
    t = vm.sh("composer status")[1]
    print(t)
    check("it reads the buffers in place", "read in place" in t, t)
    swaps()
    vm.sh("kill %d" % next(pid for pid, name in vm._names.items() if name == "composetest"))
    vm.sh("sleep 1", 20)
    vm.sh("composer flip on", ok=True)
    compose()
    steps("the composer draws and the screen flips")
    t = vm.sh("composer status")[1]
    print(t)
    check("the screen flips to the composer's buffers", "shown by a flip" in t and "WRONG" not in t, t)
finally:
    vm.stop()
    if os.path.exists(vm.disk):
        os.remove(vm.disk)
print("%d failed" % failed)
sys.exit(1 if failed else 0)
