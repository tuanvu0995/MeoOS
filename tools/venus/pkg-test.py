#!/usr/bin/env python3
"""Test and measure the package meo-vulkan and the programs that depend on it (docs/graphics/vulkan-package.md).

    make BUILD=<build> && make -C senfs tool
    tools/venus/pkg-test.py <build> --tree <tree> --sysroot <dir> [--qemu <qemu with Venus>] [--no-gpu-only | --fps]

--tree and --sysroot are those of package.py. The first machine has no GPU: installing, updating the library,
refusals, the error a program prints, removal. The second has Venus (VK_DRIVER_FILES and DYLD_FALLBACK_LIBRARY_PATH as for "make
qemu-venus"; QEMU opens a window) and runs the programs, does what a user does with vk-triangle (Start menu, maximize, minimize, close, End task, an
update of the library while it runs) and takes numbers. The clicks are for an image of 800x600, the default.
--fps measures frames a second instead, in an image built with GUI_W=1280 GUI_H=800 so that a window of 800x600
fits; a sample during which another QEMU or a compiler ran is not counted. Uses its own disk in
<build>/vulkan-pkg and stops only the QEMU processes it started."""
import argparse, os, re, subprocess, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import guiperf as gp  # noqa: E402

SENFS = os.path.join(ROOT, "senfs", "build", "senfs")
results, numbers = [], []


def check(ok, what, detail=""):
    results.append(bool(ok))
    print("%s  %s" % ("PASS" if ok else "FAIL", what), flush=True)
    if not ok and detail:
        print("      " + detail.strip().replace("\n", "\n      "), flush=True)


def number(what, value):
    numbers.append((what, value))
    print("NUMBER  %s: %s" % (what, value), flush=True)


def run(vm, command, timeout=60):
    """(exit status, output, seconds) of a shell command."""
    began = time.time()
    text = vm.sh(command + "; echo @@$?@@", timeout)
    took = time.time() - began
    m = re.search(r"@@(\d+)@@", text)
    return (int(m.group(1)) if m else -1), text, took


def expect(vm, what, command, ok=True, says="", timeout=60):
    status, out, took = run(vm, command, timeout)
    check((status == 0) == ok and re.search(says, out), what, out)
    return out, took


def installed(vm):
    return set(re.findall(r"^(meo-vulkan|vktest|tri|wsitest|vk-triangle)\s", vm.sh("pkg list"), re.M))


def make_disk(args, out, packages):
    disk = os.path.join(out, "disk.img")
    with open(disk, "wb") as f:
        f.truncate(256 << 20)
    vm = boot(args, disk, out, "format")
    vm.sh("sync")
    time.sleep(1)
    vm.quit()
    for folder, source in (("inbox", "meo-vulkan"), ("inbox", "vktest"), ("inbox", "tri"), ("inbox", "wsitest"), ("inbox", "vk-triangle"),
                           ("alone", "vktest"), ("third", "vktest"), ("third", "third-party/meo-vulkan"),
                           ("newer", "newer/meo-vulkan"), ("abi2", "abi2/meo-vulkan")):
        subprocess.run([SENFS, "put", "--parents", disk, os.path.join(packages, source + ".c3pkg"),
                        "/data/%s/%s.c3pkg" % (folder, os.path.basename(source))], check=True,
                       stdout=subprocess.DEVNULL)
    return disk


def boot(args, disk, out, tag):
    vm = gp.VM(os.path.join(args.build, "c3os.elf"), disk, out, None, tag)
    try:
        vm.login()
    except BaseException:
        vm.quit()
        raise
    return vm


def without_gpu(args, disk, out):
    vm = boot(args, disk, out, "nogpu")
    try:
        expect(vm, "an app whose library is nowhere is refused", "pkg install /data/alone/vktest.c3pkg", False,
               "(?i)librar")
        expect(vm, "a library signed by a third party is refused", "pkg install /data/third/meo-vulkan.c3pkg", False)
        expect(vm, "and as the library beside an app", "pkg install /data/third/vktest.c3pkg", False)
        check(not installed(vm), "nothing of the refused ones is installed", vm.sh("pkg list"))
        expect(vm, "an app is installed with its library", "pkg install /data/inbox/vktest.c3pkg", timeout=180)
        check(installed(vm) == {"meo-vulkan", "vktest"}, "both are listed", vm.sh("pkg list"))
        expect(vm, "without a GPU the program says so and ends", "vktest", False, "vktest FAIL: no usable GPU")
        expect(vm, "the library is not removed while an app needs it", "pkg remove meo-vulkan", False, "vktest")
        updates(vm)
        expect(vm, "removing the app", "pkg remove vktest")
        check(not installed(vm), "takes the library that came with it", vm.sh("pkg list"))
    finally:
        vm.quit()


def version(vm):
    m = re.search(r"(\d+\.\d+\.\d+)", vm.sh("pkg list | grep meo-vulkan"))
    return m.group(1) if m else None


def updates(vm):
    """Update the library while an app that needs it is installed; what is left installed is version 1.2.0."""
    expect(vm, "a library of another ABI is refused while an app needs this one",
           "pkg install /data/abi2/meo-vulkan.c3pkg", False, "needs this library", timeout=180)
    expect(vm, "a newer library is installed over it", "pkg install /data/newer/meo-vulkan.c3pkg", timeout=180)
    check(version(vm) == "1.2.0", "and is listed with its version", vm.sh("pkg list"))
    expect(vm, "the app still loads it", "vktest", False, "vktest FAIL: no usable GPU")
    expect(vm, "an older library is refused", "pkg install /data/inbox/meo-vulkan.c3pkg", False, timeout=180)


def meminfo_mb(vm):
    m = re.search(r"MemAvailable:\s+(\d+) kB", vm.sh("cat /proc/meminfo"))
    return int(m.group(1)) / 1024


def processes(vm, name):
    """The rows of /proc/procs of an app, by column name. Programs in the background print on the same console,
    so only lines that are rows count."""
    lines = vm.sh("cat /proc/procs").splitlines()
    head = next(l.split() for l in lines if "RSS_KB" in l)
    rows = [l.split() for l in lines if re.match(r"\d+ +\d+ +\d+ ", l)]
    return [dict(zip(head, r)) for r in rows if len(r) == len(head) and r[head.index("APP_ID")] == name]


def rss_mb(vm, name):
    return [int(p["RSS_KB"]) / 1024 for p in processes(vm, name)]


def window(vm, program, arguments, label):
    """Run a program in its window for a while: time to the first frame as the host sees it, and frames a second."""
    with vm.lock:
        vm.buf = ""
    began = time.time()
    vm.send(program + " " + arguments + "; echo @@$?@@\r")
    name = program.split()[0]
    head = vm.wait_for(r"%s: first frame \d+ ms[^\n]*\n" % name, 60)
    first = time.time() - began
    text = head + vm.wait_for(r"@@\d+@@\r?\n", 90)
    rate = re.search(r"(\d+) frames[^\n]*?,\s*(\d+) a second", text)
    size = re.search(r"window (\d+x\d+)", text)
    inside = re.search(r"first frame (\d+) ms", text)
    check(rate and "@@0@@" in text, "%s draws in a window (%s)" % (name, label), text)
    if rate:
        number("%s %s, window %s: frames a second" % (name, label, size.group(1)), rate.group(2))
    number("%s %s: first frame, from the command / from main()" % (name, label),
           "%.0f ms / %s ms" % (first * 1000, inside.group(1)))
    time.sleep(1.0)
    return (int(rate.group(2)) if rate else None), size.group(1)


TRIANGLE = "Vulkan triangle"


def running(vm, name):
    return bool(processes(vm, name))


def wait_until(condition, seconds=20):
    end = time.time() + seconds
    while time.time() < end:
        value = condition()
        if value:
            return value
        time.sleep(0.5)
    return None


def start_from_menu(vm):
    """The Start menu: the logo cell, the name in the search field, the only result."""
    vm.click(16, 12)
    time.sleep(1.0)
    vm.type("vulkan tri")
    time.sleep(0.8)
    vm.click(80, 68)
    return wait_until(lambda: vm.windows().get(TRIANGLE), 30)


def cpu_percent(vm, name, seconds=4):
    vm.reset()
    time.sleep(seconds)
    st = vm.stats()
    return sum(100.0 * v / st["wall_us"] for k, v in st["tasks"].items() if name in k)


def as_a_user(vm):
    window = start_from_menu(vm)
    check(window and (window.w, window.h) == (320, 320), "started from the Start menu, it opens its window", str(vm.windows()))
    if not window:
        return
    time.sleep(3)
    check(running(vm, "vk-triangle"), "and stays", vm.sh("cat /proc/procs"))
    number("vk-triangle in a 320x320 window: CPU, one processor = 100 %", "%.1f %%" % cpu_percent(vm, "vk-triangle"))

    vm.click(*window.button(2))
    large = wait_until(lambda: (w := vm.windows().get(TRIANGLE)) and w.w > 320 and w)
    time.sleep(2)
    check(large and running(vm, "vk-triangle"), "maximized, it goes on drawing", str(vm.windows()))
    if large:
        number("vk-triangle maximized", "%dx%d, CPU %.1f %%" % (large.w, large.h, cpu_percent(vm, "vk-triangle")))
        vm.click(*vm.windows()[TRIANGLE].button(2))
    small = wait_until(lambda: (w := vm.windows().get(TRIANGLE)) and w.w == 320 and w)
    check(small and running(vm, "vk-triangle"), "and back to its size", str(vm.windows()))

    vm.click(*vm.windows()[TRIANGLE].button(1))
    hidden = wait_until(lambda: (w := vm.windows().get(TRIANGLE)) and w.min and w)
    time.sleep(1)
    check(hidden and running(vm, "vk-triangle"), "minimized, it goes on running", str(vm.windows()))
    if hidden:
        number("vk-triangle minimized: CPU", "%.1f %%" % cpu_percent(vm, "vk-triangle"))
        vm.click(hidden.chip_x, hidden.chip_y)
    check(wait_until(lambda: (w := vm.windows().get(TRIANGLE)) and not w.min), "and comes back from the top bar",
          str(vm.windows()))

    time.sleep(1)
    vm.click(*vm.windows()[TRIANGLE].button(0))
    check(wait_until(lambda: not running(vm, "vk-triangle")) and TRIANGLE not in vm.windows(),
          "the close button ends it", vm.sh("cat /proc/procs"))

    check(start_from_menu(vm), "started again", str(vm.windows()))
    time.sleep(1)
    vm.sh("taskmgr &")
    manager = wait_until(lambda: vm.windows().get("Task Manager"))
    time.sleep(3)
    if manager:
        # the first row (the list is by CPU use), the End task button, the same in the question it asks
        for x, y in ((98, 249), (452, 462), (381, 281)):
            vm.click(manager.x + x, manager.y + y)
            time.sleep(1.0)
    check(manager and wait_until(lambda: not running(vm, "vk-triangle")) and running(vm, "taskmgr"),
          "End task in Task Manager ends it", vm.sh("cat /proc/procs"))
    check(TRIANGLE not in vm.windows(), "and its window goes", str(vm.windows()))
    if manager:
        vm.click(*vm.windows()["Task Manager"].button(0))
        time.sleep(1)


def update_while_running(vm):
    started = start_from_menu(vm)
    check(started, "running again", str(vm.windows()))
    if not started:
        return
    time.sleep(2)
    expect(vm, "the library is updated while the program runs", "pkg install /data/newer/meo-vulkan.c3pkg",
           timeout=180)
    check(version(vm) == "1.2.0", "the new version is listed", vm.sh("pkg list"))
    check(wait_until(lambda: not running(vm, "vk-triangle")) and TRIANGLE not in vm.windows(),
          "the program was stopped for it", vm.sh("cat /proc/procs"))
    window = start_from_menu(vm)
    time.sleep(2)
    check(window and running(vm, "vk-triangle"), "and runs with the new library", str(vm.windows()))
    if window:
        vm.click(*vm.windows()[TRIANGLE].button(0))
        wait_until(lambda: not running(vm, "vk-triangle"))


def swapchain_memory(vm):
    """1000 swapchains one after the other keep no memory. The program is in the background, so that the shell can
    be asked in the pauses it makes. The first marks are taken apart from the last: the driver's own pools grow once,
    by 8 MB in some programs, which a leak would not stop doing."""
    free, resident = [], []
    with vm.lock:
        vm.buf = ""
    vm.send("wsitest leak 1000 &\r")
    for mark in ("warm", "half", "made anew"):
        vm.wait_for(r"wsitest: %s\r?\n" % mark, 300)
        resident.append(sum(rss_mb(vm, "wsitest")))
        free.append(meminfo_mb(vm))
    check(wait_until(lambda: not running(vm, "wsitest")), "1000 swapchains one after the other",
          vm.sh("cat /proc/procs"))
    number("wsitest leak: resident after 10, 510, 1010 swapchains", "%.1f, %.1f, %.1f MB" % tuple(resident))
    number("wsitest leak: free memory after 10, 510, 1010 swapchains", "%.1f, %.1f, %.1f MB" % tuple(free))
    check(0 < resident[1] and resident[2] - resident[1] < 2 and free[1] - free[2] < 4, "and no memory is kept",
          str((resident, free)))


def window_system(vm):
    """Surfaces and swapchains: wsitest's own checks, its memory over 1000 swapchains, and ending it mid-frame."""
    out, _ = expect(vm, "wsitest passes", "wsitest", says="wsitest: passed", timeout=180)
    frames = re.search(r"60 frames, FIFO (\d+) ms, IMMEDIATE (\d+) ms", out)
    if frames:
        number("60 frames of 320x240 and more, FIFO / IMMEDIATE", "%s / %s ms" % frames.groups())

    swapchain_memory(vm)

    vm.sh("wsitest loop &")
    started = wait_until(lambda: running(vm, "wsitest") and vm.windows().get("Vulkan window test"))
    time.sleep(2)
    pids = [p["PID"] for p in processes(vm, "wsitest")]
    check(started and pids, "presenting in a loop", vm.sh("cat /proc/procs"))
    for pid in pids:
        vm.sh("kill " + pid)
    check(wait_until(lambda: not running(vm, "wsitest")) and "Vulkan window test" not in vm.windows(),
          "killed while presenting, the program and its window go", str(vm.windows()))
    expect(vm, "and the next one runs as before", "wsitest", says="wsitest: passed", timeout=180)


def others_busy(vm):
    """Names of other QEMUs and compilers running on the host right now."""
    out = subprocess.run(["ps", "-axo", "pid=,comm="], capture_output=True, text=True).stdout
    found = set()
    for line in out.splitlines():
        pid, _, command = line.strip().partition(" ")
        name = os.path.basename(command.strip())
        if int(pid) != vm.p.pid and re.match(r"qemu-system|rustc$|cc1|clang|ninja$|.*-gcc", name):
            found.add(name)
    return found


def frame_rates(args, disk, out):
    gp.SCREEN = "virtio-gpu-gl-pci,hostmem=256M,blob=true,venus=true"
    gp.DISPLAY = "cocoa,gl=es"
    vm = boot(args, disk, out, "fps")
    rates = {}
    try:
        for name in ("meo-vulkan", "tri", "vk-triangle"):
            expect(vm, "install " + name, "pkg install /data/inbox/%s.c3pkg" % name, timeout=180)
        for turn in range(3):
            for side in ((320, 320), (800, 600)):
                for pause in ("", " nowait"):
                    for program, arguments in (("tri", "window 10 %d %d%s"), ("vk-triangle", "10 %d %d%s")):
                        before = others_busy(vm)
                        # vk-triangle waits for the screen unless told: compare both with and without tri's pause
                        word = pause or (" pause" if program == "vk-triangle" else "")
                        rate, size = window(vm, program, arguments % (side + (word,)), "turn %d%s" % (turn + 1, pause))
                        busy = before | others_busy(vm)
                        if busy:
                            print("not counted, the host also ran: %s" % ", ".join(sorted(busy)), flush=True)
                        elif rate:
                            rates.setdefault((program, size, pause or " 8 ms pause"), []).append(rate)
                window(vm, "vk-triangle", "10 %d %d" % side, "turn %d FIFO" % (turn + 1))
        for (program, size, pause), seen in sorted(rates.items()):
            number("QUIET %s %s%s: frames a second" % (program, size, pause), ", ".join(map(str, seen)))
    finally:
        vm.quit()


def with_gpu(args, disk, out):
    gp.SCREEN = "virtio-gpu-gl-pci,hostmem=256M,blob=true,venus=true"
    gp.DISPLAY = "cocoa,gl=es"
    vm = boot(args, disk, out, "venus")
    try:
        for name in ("meo-vulkan", "vktest", "tri", "wsitest", "vk-triangle"):
            _, took = expect(vm, "install " + name, "pkg install /data/inbox/%s.c3pkg" % name, timeout=180)
            number("install " + name, "%.0f ms" % (took * 1000))
        number("pkg info meo-vulkan", " | ".join(
            l.strip() for l in vm.sh("pkg info meo-vulkan").splitlines() if re.search(r"(?i)size", l)))

        for turn in ("first after the boot", "again"):
            _, took = expect(vm, "vktest passes, " + turn, "vktest", says="vktest: passed", timeout=120)
            number("vktest, whole run, " + turn, "%.0f ms" % (took * 1000))
        expect(vm, "tri's pixels are right", "tri", says="tri: passed", timeout=120)

        window_system(vm)
        window(vm, "tri", "window 5 320 320", "a short run")
        window(vm, "vk-triangle", "5 320 320", "a short run")
        as_a_user(vm)
        update_while_running(vm)

        for name, command in (("tri", "tri window 60 320 320"), ("vk-triangle", "vk-triangle 60 320 320")):
            free = [meminfo_mb(vm)]
            for count in (1, 2, 3):
                vm.sh(command + " &")
                time.sleep(5)
                free.append(meminfo_mb(vm))
                number("%s x%d: RSS of each" % (name, count), ", ".join("%.1f MB" % v for v in rss_mb(vm, name)))
            number("%s: memory taken by the 1st, 2nd, 3rd program" % name,
                   ", ".join("%.1f MB" % (free[i] - free[i + 1]) for i in range(3)))
            time.sleep(62)

        vm.sh("sandbox deny vktest gpu")
        expect(vm, "with the permission switched off the program says there is no GPU", "vktest", False,
               "vktest FAIL: no usable GPU", timeout=120)

        expect(vm, "the library is not removed while apps need it", "pkg remove meo-vulkan", False, "tri")
        for name in ("vktest", "tri", "wsitest", "vk-triangle"):
            expect(vm, "remove " + name, "pkg remove " + name)
        check(installed(vm) == {"meo-vulkan"}, "a library installed by name stays", vm.sh("pkg list"))
        expect(vm, "and is removed when nothing needs it", "pkg remove meo-vulkan")
        check(not installed(vm), "nothing is left", vm.sh("pkg list"))
    finally:
        vm.quit()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("build")
    ap.add_argument("--tree", required=True)
    ap.add_argument("--sysroot", required=True)
    ap.add_argument("--qemu", default="qemu-system-aarch64")
    ap.add_argument("--no-gpu-only", action="store_true")
    ap.add_argument("--fps", action="store_true")
    args = ap.parse_args()
    args.build = os.path.abspath(args.build)
    out = os.path.join(args.build, "vulkan-pkg")
    packages = os.path.join(out, "packages")
    os.makedirs(out, exist_ok=True)
    subprocess.run([sys.executable, "-I", os.path.join(HERE, "package.py"), "--tree", args.tree, "--sysroot",
                    args.sysroot, "--keys", os.path.join(args.build, "keys"), "--out", packages], check=True)
    for name in ("meo-vulkan", "vktest", "tri", "wsitest", "vk-triangle"):
        number("package file " + name, "%d bytes" % os.path.getsize(os.path.join(packages, name + ".c3pkg")))
    gp.QEMU, gp.CPU, gp.MEMORY = args.qemu, ["-accel", "hvf", "-cpu", "host"], "512M"
    os.environ.setdefault("QEMU_SMP", "4")
    disk = make_disk(args, out, packages)
    if args.fps:
        frame_rates(args, disk, out)
    else:
        without_gpu(args, disk, out)
        if not args.no_gpu_only:
            with_gpu(args, disk, out)
    with open(os.path.join(out, "numbers.txt"), "w") as f:
        f.writelines("%s: %s\n" % n for n in numbers)
    print("\n%d of %d checks passed" % (sum(results), len(results)))
    return 0 if all(results) else 1


if __name__ == "__main__":
    sys.exit(main())
