#!/usr/bin/env python3
"""Measure the plain CPU path and the GPU composer's two modes, "scene" and "windows", and print one table
(docs/graphics/gpu-compositor.md, "Measuring the two modes").

    tools/gpu-measure.py --qemu <qemu with Venus> --disk <disk with the composer> [--runs 3]
                         [--elf build-vulkan/c3os.elf] [--out DIR]

The kernel is a test build (make TESTS=1: the composer is a program on the disk), the disk holds the tree of
tools/venus/build.sh. VK_DRIVER_FILES and DYLD_FALLBACK_LIBRARY_PATH are set as for "make qemu-venus". QEMU
opens a window: the GPU needs one. Every mode and run boots its own machine on a private copy of the disk and
runs the scenarios of tools/guiperf.py. The screen's size is the guest's: measure each size with its own
--elf or --out.
"""
import argparse, os, re, shutil, statistics, subprocess, sys, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import guiperf as gp

MODES = ("cpu", "scene", "windows")       # "cpu": no composer, the plain CPU path
COMPOSER = "/data/apps/composer/app.elf"


def composer_status(vm):
    text = vm.sh("composer status")
    def num(pattern, default=0):
        m = re.search(pattern, text)
        return int(m.group(1)) if m else default
    return {"composing": ": composing" in text,
            "to_screen_avg_us": num(r"after (\d+) us on average"), "to_screen_max_us": num(r"(\d+) at most"),
            "uploaded_px": num(r"(\d+) px uploaded"), "composed_px": num(r"(\d+) px composed"),
            "buffer_kb": num(r"buffer (\d+) kB"), "resizes": num(r"(\d+) resizes"),
            "no_room": num(r"(\d+) frames with no room")}


def kernel_heap_mb(vm):
    m = re.search(r"KernelUsed:\s+(\d+) kB", vm.sh("cat /proc/meminfo"))
    return int(m.group(1)) / 1024 if m else 0


def composer_rss_mb(vm):
    """The composer's resident memory in the guest, from /proc/procs (the column RSS_KB); 0 without one."""
    lines = vm.sh("cat /proc/procs").splitlines()
    head = next((l.split() for l in lines if "RSS_KB" in l), None)
    row = next((l.split() for l in lines if "composer" in l and "cat " not in l), None)
    return int(row[head.index("RSS_KB")]) / 1024 if head and row else 0


def guest_used_mb(vm):
    text = vm.sh("cat /proc/meminfo")
    kb = {k: int(v) for k, v in re.findall(r"(\w+):\s+(\d+) kB", text)}
    free = kb.get("MemAvailable", kb.get("MemFree", 0))
    return (kb.get("MemTotal", 0) - free) / 1024


def host_rss_mb(vm):
    out = subprocess.run(["ps", "-o", "rss=", "-p", str(vm.p.pid)], capture_output=True, text=True).stdout
    return int(out.strip() or 0) / 1024


def pixels_against_cpu(vm, mode):
    """Keep what the screen holds while composing, end the composer so that the CPU draws, and count the pixels
    that differ ("composer save" and "diff" of a test build). Starts a composer again. None: not comparable."""
    vm.sh("composer save")
    pid = next((l.split()[0] for l in vm.sh("cat /proc/procs").splitlines()
                if "composer" in l and "cat " not in l), None)
    if pid is None:
        return None
    vm.sh(f"kill {pid}")
    time.sleep(1.5)
    m = re.search(r"(\d+) pixels differ below the bar", vm.sh("composer diff"))
    start_composer(vm, mode)
    return int(m.group(1)) if m else None


def start_composer(vm, mode):
    vm.sh(f"composer mode {mode}")
    vm.sh(f"{COMPOSER} &")
    end = time.time() + 30
    while time.time() < end:
        if composer_status(vm)["composing"]:
            return
        vm.move(100 + int(time.time() * 10) % 50, 300)      # damage, so that there is a frame
        time.sleep(0.5)
    raise RuntimeError("the composer does not compose: " + vm.sh("composer status"))


def one_run(args, mode, run, results, pixels):
    vm = gp.boot(args, f"{mode}{run}")
    try:
        vm.sh("echo The quick brown fox jumps over the lazy dog. > /notes.txt")
        before = guest_used_mb(vm)
        if mode != "cpu":
            start_composer(vm, mode)
        reset = vm.reset
        vm.reset = lambda: (vm.sh("composer reset"), reset())       # both sets of counters start together
        steps = [("idle desktop", lambda: gp.scenario_idle(vm)),
                 ("5 windows, static", lambda: gp.scenario_static(vm, gp.APPS5)),
                 ("drag a window", lambda: gp.scenario_drag(vm)),
                 ("typing in Editor", lambda: gp.scenario_typing(vm)),
                 ("single keys in Editor", lambda: gp.scenario_key_latency(vm)),
                 ("open/close x8", lambda: gp.scenario_openclose(vm)),
                 ("maximize/restore x4", lambda: gp.scenario_maximize(vm)),
                 ("minimize/restore x4", lambda: gp.scenario_minimize(vm))]
        for name, fn in steps:
            st = fn()
            s = gp.summarize(st)
            s.update(composer_status(vm))
            if not s.pop("composing") and mode != "cpu":
                print(f"WARNING: {mode} {name}: the composer stopped composing: {vm.sh('composer status')}", flush=True)
            s["composer_cpu_pct"] = sum(100.0 * v / st["wall_us"] for k, v in st["tasks"].items()
                                        if "composer" in k or k.startswith("/data/apps/comp"))     # the kernel cuts long names
            s["used_mb"] = guest_used_mb(vm)
            s["composer_mb"] = s["used_mb"] - before
            s["host_mb"] = host_rss_mb(vm)
            s["heap_mb"], s["rss_mb"] = kernel_heap_mb(vm), composer_rss_mb(vm)
            results.setdefault((name, mode), []).append(s)
            print(f"run {run} {mode} {name}: frame {s['ft_avg_us']}/{s['ft_p95_us']} us, "
                  f"to screen {s['to_screen_avg_us']} us, uploaded {s['uploaded_px']} px", flush=True)
    finally:
        gp.shutdown(vm)


def pixel_run(args, mode):
    """A boot of its own, with windows that change nothing by themselves: a clock, a task list or a text caret
    would count as a difference."""
    vm = gp.boot(args, f"pixels-{mode}")
    try:
        start_composer(vm, mode)
        gp.open_apps(vm, ["hellogui", "explorer"])
        time.sleep(5)
        return pixels_against_cpu(vm, mode)
    finally:
        gp.shutdown(vm)


def table(results, names):
    columns = [("frame avg us", "ft_avg_us"), ("p95 us", "ft_p95_us"), ("max us", "ft_max_us"),
               ("to screen avg us", "to_screen_avg_us"), ("max us", "to_screen_max_us"), ("gui CPU %", "gui_cpu_pct"),
               ("composer CPU %", "composer_cpu_pct"), ("uploaded px", "uploaded_px"),
               ("composed px", "composed_px"), ("buffer kB", "buffer_kb"), ("resizes", "resizes"),
               ("no room", "no_room"), ("guest used MB", "used_mb"), ("since no composer MB", "composer_mb"),
               ("kernel heap MB", "heap_mb"), ("composer RSS MB", "rss_mb"),
               ("QEMU MB", "host_mb")]
    rows = ["| Scenario | Mode | " + " | ".join(c for c, _ in columns) + " |",
            "|---|---|" + "---|" * len(columns)]
    for name in names:
        for mode in MODES:
            runs = results.get((name, mode))
            if not runs:
                continue
            cells = []
            for _, key in columns:
                mid = statistics.median(r[key] for r in runs)
                cells.append(f"{mid:.1f}" if isinstance(mid, float) and mid != int(mid) else f"{int(mid)}")
            rows.append(f"| {name} | {mode} | " + " | ".join(cells) + " |")
    return "\n".join(rows)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--qemu", required=True)
    ap.add_argument("--disk", required=True)
    ap.add_argument("--elf", default=os.path.join(gp.ROOT, "build-vulkan", "c3os.elf"))
    ap.add_argument("--out", default=os.path.join(gp.ROOT, "build-vulkan", "gpu-measure"))
    ap.add_argument("--display", default="cocoa,gl=es")
    ap.add_argument("--memory", default="512M")
    ap.add_argument("--runs", type=int, default=3)
    args = ap.parse_args()
    args.icount = None
    gp.QEMU, gp.CPU, gp.MEMORY, gp.DISPLAY = args.qemu, ["-accel", "hvf", "-cpu", "host"], args.memory, args.display
    gp.SCREEN = "virtio-gpu-gl-pci,hostmem=256M,blob=true,venus=true"
    gp.MACHINE = "virt,gic-version=3,highmem-ecam=off"
    os.makedirs(args.out, exist_ok=True)
    shutil.copyfile(args.disk, os.path.join(args.out, "disk-template.img"))      # gp.boot() copies it per run
    results, pixels = {}, {}
    for run in range(args.runs):
        for mode in MODES:                                  # alternating: a busy host affects both alike
            one_run(args, mode, run, results, pixels)
    for mode in MODES[1:]:
        pixels[mode] = pixel_run(args, mode)
    names = list(dict.fromkeys(name for name, _ in results))
    text = table(results, names)
    for mode in MODES[1:]:
        n = pixels.get(mode)
        text += f"\n\nPixels of {mode} and the CPU path below the bar, 2 quiet windows: " + \
                ("not compared." if n is None else f"{n} differ.")
    with open(os.path.join(args.out, "table.md"), "w") as f:
        f.write(text + "\n")
    print("\n" + text)


if __name__ == "__main__":
    main()
