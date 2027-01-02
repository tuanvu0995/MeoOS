#!/usr/bin/env python3
"""Regression test of user processes in QEMU (docs/kernel/syscall-design.md).

usage: tools/proc-test.py [build directory [RAM]]  (default: build-arm64 128M, or build-amd64 256M)

ARCH=amd64 in the environment tests the amd64 build (the machine of tests/arch/amd64.py); two checks that are
ARM64's alone are left out there, and the Linux program (the calls only x86-64 Linux has are missing).

Builds an image with the C test programs of user/tests in <build directory>-tests (make TESTS=1): a normal
image does not contain them.

Boots the kernel without a window, logs in on the serial console and checks that programs run as
processes, that faults stay inside the faulting process and that all memory comes back. The console
log of the run is kept in <build directory>/proc-test.log."""
import os
import re
import subprocess
import sys
import tempfile
import threading
import time
import hostsdk  # noqa: F401  (SDKROOT on macOS)

amd64 = os.environ.get("ARCH") == "amd64"
build = (sys.argv[1] if len(sys.argv) > 1 else "build-amd64" if amd64 else "build-arm64").rstrip("/") + "-tests"
root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
image = os.environ.get("C3_TEST_IMAGE")      # the image of a test round (tools/test-round.py): nothing to build
if image:
    build = image
made = None if image else subprocess.run(["nice", "make", "-C", root, "-j7", "BUILD=" + build, "TESTS=1"]
                                         + (["SOC=qemu-pc"] if amd64 else []), capture_output=True, text=True)
if made and made.returncode:
    sys.exit("proc-test: the build failed:\n" + (made.stdout + made.stderr)[-3000:])
build = os.path.join(root, build) if not os.path.isabs(build) else build
mem = sys.argv[2] if len(sys.argv) > 2 else "256M" if amd64 else "128M"      # RAM of the machine, as QEMU's -m takes it


def build_linux_probe():
    """tools/linux-probe built as an ordinary static-PIE Linux program, or None and why: it needs rustup's
    target aarch64-unknown-linux-musl (rustup target add aarch64-unknown-linux-musl)."""
    cargo_bin = os.path.expanduser("~/.cargo/bin")
    env = dict(os.environ, PATH=cargo_bin + os.pathsep + os.environ.get("PATH", ""),
               CARGO_TARGET_DIR=os.path.join(build, "linux-probe"))
    target = "aarch64-unknown-linux-musl"
    try:
        have = subprocess.run(["rustc", "--print", "target-libdir", "--target", target], capture_output=True, text=True,
                              env=env, cwd=root)
        if have.returncode or not os.path.isdir(have.stdout.strip()):
            return None, f"rustc has no {target} target"
        # Rust does not make static-PIE programs for this target by itself (it links the start file of a fixed
        # one even with -pie, and nothing then relocates), so name musl's static-PIE start file
        crt = os.path.join(have.stdout.strip(), "self-contained")
        env["RUSTFLAGS"] = " ".join(["-C linker=rust-lld -C relocation-model=pie -C link-self-contained=no",
                                     "-C link-arg=-pie -C link-arg=--no-dynamic-linker"]
                                    + [f"-C link-arg={os.path.join(crt, o)}" for o in ("rcrt1.o", "crti.o", "crtn.o")]
                                    + [f"-L {crt}"])
        made = subprocess.run(["nice", "cargo", "build", "-j2", "--release", "--target", target, "--manifest-path",
                               os.path.join(root, "tools", "linux-probe", "Cargo.toml")], capture_output=True, text=True, env=env)
    except OSError as e:
        return None, str(e)
    if made.returncode:
        sys.exit("proc-test: the Linux probe did not build:\n" + made.stderr[-3000:])
    return os.path.join(env["CARGO_TARGET_DIR"], target, "release", "linux-probe"), ""


linux_probe, no_probe = (None, "amd64: planned") if amd64 else build_linux_probe()
disk = tempfile.NamedTemporaryFile(suffix=".img", delete=False)
disk.truncate(64 << 20)
disk.close()
if amd64:
    sys.path.insert(0, os.path.join(root, "tests", "arch"))
    import amd64 as machine
    command = [machine.QEMU] + machine.qemu_args(os.path.join(build, machine.KERNEL), disk.name, mem) + [
        "-display", "none", "-serial", "stdio", "-monitor", "none"] + machine.smp_args(int(os.environ.get("QEMU_SMP", "1")))
else:
    command = (
        ["qemu-system-aarch64", "-M", "virt,gic-version=2", "-cpu", "cortex-a57", "-smp", os.environ.get("QEMU_SMP", "2"), "-m", mem,
         "-kernel", os.path.join(build, "c3os.elf"), "-device", "ramfb", "-device", "virtio-keyboard-device",
         "-device", "virtio-tablet-device", "-global", "virtio-mmio.force-legacy=false",
         "-drive", f"file={disk.name},if=none,format=raw,id=hd0", "-device", "virtio-blk-device,drive=hd0", "-device", "virtio-rng-device",
         "-display", "none", "-serial", "stdio", "-monitor", "none"]
        + (["-fw_cfg", "name=opt/c3os/linux-probe,file=" + linux_probe] if linux_probe else []))
qemu = subprocess.Popen(
    command,
    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
out = bytearray()


def reader():
    while True:
        data = qemu.stdout.read1(4096)
        if not data:
            break
        out.extend(data)


threading.Thread(target=reader, daemon=True).start()


def wait_for(text, seconds, start=0):
    end = time.time() + seconds
    while time.time() < end:
        if text.encode() in out[start:]:
            return True
        time.sleep(0.05)
    return False


def run(cmd, seconds=60):
    """Type a command and return what it printed up to the next prompt."""
    start = len(out)
    qemu.stdin.write((cmd + "\r").encode())
    qemu.stdin.flush()
    end = time.time() + seconds
    while time.time() < end:
        text = out[start:].decode(errors="replace")
        if text.count("root@meoos") >= 1 and text.rstrip().endswith("#"):
            return text
        time.sleep(0.05)
    raise TimeoutError(f"no prompt {seconds} s after: {cmd}")


def until(cmd, done, seconds=60):
    """Repeat a command until done(output) holds: a loaded host makes the emulated machine slow."""
    end = time.time() + seconds
    while True:
        text = run(cmd)
        if done(text) or time.time() > end:
            return text
        time.sleep(0.5)


failed = 0


def check(name, ok, detail=""):
    global failed
    print(("ok   " if ok else "FAIL ") + name + (("\n     " + detail.strip().replace("\n", "\n     ")) if not ok and detail else ""))
    failed += 0 if ok else 1


def pages_free():
    m = re.search(r"PagesFree:\s+(\d+)", run("cat /proc/meminfo"))
    return int(m.group(1)) if m else -1


# What is free or held by the file system's cache of nodes. That cache counts as used, stays until the volume is
# unmounted and grows with what was read (on a large machine for a long while): no program's loss.
def unheld(text):
    m = [re.search(name + r":\s+(\d+)", text) for name in ("PagesFree", "FsCache")]
    return int(m[0].group(1)) + int(m[1].group(1)) if all(m) else -1


def pages_unheld():
    return unheld(run("cat /proc/meminfo"))


def settle(before):
    until("cat /proc/meminfo", lambda text: unheld(text) == before, 20)


try:
    check("boot", wait_for("login:", 30), out.decode(errors="replace")[-400:])
    wait_for("[gui]", 10)
    qemu.stdin.write(b"root\r")
    qemu.stdin.flush()
    check("login", wait_for("root@meoos", 10))
    want = min(int(os.environ.get("QEMU_SMP", "1" if amd64 else "2")), 32 if amd64 else 8)
    came = len(set(re.findall(rb"\[smp\] cpu (\d+) online", bytes(out)))) + 1
    check(f"every processor core came up ({came} of {want})", came == want)
    time.sleep(0.5)
    # A file system may keep its cache in pool pages that it takes as it first needs them and then holds (SenFS:
    # every commit adds to it until it is full). Fill it before the baseline: many small writes, each committed.
    run("i=0; while [ $i -lt 300 ]; do echo $i > /tmp/warm; sync; i=$((i+1)); done; rm /tmp/warm; sync", 120)
    # ---- the atlases of the other interface sizes (user/tests/atlastest.c) ----
    # before the baseline: what it unpacks stays until restart
    t = run("atlastest", 120)
    check("text at another interface size from several processes", "atlastest: all passed" in t, t)
    before = pages_unheld()
    t = run("chello MeoOS")
    check("C program runs as a process", "Hello, MeoOS! I am process" in t, t)
    t = run("chello test", 40)
    check("system calls (files, memory, time, bad pointers, batch)", "all tests passed" in t, t)
    if not amd64:                                       # reading the thread pointer needs no system call on ARM64
        t = run("chello tls") + run("chello tls")
        check("a new process starts without the thread pointer of an earlier one",
              t.count("tls at start: 0\r") == 2 or t.count("tls at start: 0\n") == 2, t)
    t = run("chello badtls")
    check("a thread pointer above user space is refused, and the system goes on",
          "badtls 0: set=-22 clone=-22" in t and "badtls 1: set=-22 clone=-22" in t and "EXCEPTION" not in t, t)
    t = run("chello crash")
    check("write to address 0 ends only the process", "write to a bad address" in t and "EXCEPTION" not in t, t)
    t = run("chello kernel")
    check("kernel memory is not readable", "read of a bad address" in t and "EXCEPTION" not in t, t)
    t = run("chello hog", 60)
    # the hog is ended when the pool runs short, or is refused when its own heap area (256 MB) is full
    check("memory hog is stopped, system survives", "out of memory" in t or "before the system said no" in t, t)
    # Nearly all of the pool is written and read back, so RAM up to the top is known to be usable. One process
    # holds at most 200 MB here (its heap area is 256 MB), so several hold their share at the same time.
    total = max(pages_free() // 1024 - 24, 8)
    n = (total + 199) // 200
    start = len(out)
    for i in range(n):
        run(f"chello fill {total // n} /tmp/fill-go &")
    until("cat /proc/meminfo", lambda text: (int(m.group(1)) if (m := re.search(r"PagesFree:\s+(\d+)", text)) else 1 << 40)
          < (total - (total // n) * n + 40) * 1024 + n * 2048, 60 + 2 * total)    # emulated: about 1 s per MB at worst
    qemu.stdin.write(b"echo go > /tmp/fill-go\r")     # not run(): the results arrive behind the prompt
    qemu.stdin.flush()
    good = ", 0 bad pages"     # the part of the line that stays in one piece when several programs print at once
    end = time.time() + 60 + total
    while out[start:].decode(errors="replace").count(good) < n and time.time() < end:
        time.sleep(0.2)
    t = out[start:].decode(errors="replace")
    check(f"{n} x {total // n} MB written and read back (all RAM is usable)", t.count(good) == n, t[-1500:])
    time.sleep(1)
    run("")                                             # a fresh prompt after the background output
    until("cat /proc/procs", lambda text: "chello" not in text)
    run("rm /tmp/fill-go")
    t = run("chello gui 20", 40)
    check("20 windows from one C process", "20 windows opened and closed" in t, t)
    t = run("hellogui panic")
    check("Rust panic ends only the app", "panicked" in t, t)
    run("for i in 1 2 3 4 5 6 7 8 9 10; do chello gui 1 leave; done", 60)
    for app in ("hellogui", "counter", "explorer", "editor", "taskmgr", "prefs"):
        run(app + " &")
    t = until("cat /proc/procs", lambda text: text.count("/system/apps/") == 6)
    # Let them finish starting before they are killed: a task killed inside a file operation keeps the
    # filesystem lock (docs/kernel/syscall-design.md, known limits). Started = has made system calls and, a second
    # later, most of the six have made no more (Task Manager and the counter keep polling).
    seen = {}

    def settled(text):
        rows = dict(re.findall(r"^(\d+) (?:\d+ ){7}(\d+) ", text, re.M))     # SYSCALLS
        quiet = sum(1 for pid in rows if rows[pid] != "0" and seen.get(pid) == rows[pid])
        seen.clear()
        seen.update(rows)
        time.sleep(1)
        return len(rows) == 6 and quiet >= 4

    until("cat /proc/procs", settled, 30)
    running = [a for a in ("hellogui", "counter", "explorer", "editor", "taskmgr", "prefs") if f"/system/apps/{a}" in t]
    check("six Rust apps run as system processes", len(running) == 6, t)
    # the format documented in docs/kernel/syscall-design.md
    header = ("PID SERIAL UID THREADS RUNTIME_MS RSS_KB PRIVATE_KB TABLES_KB SYSCALLS FAULTS WINDOWS SYSTEM ESSENTIAL LABEL "
              "APP_ID EXE")
    rows = [line.strip() for line in t.splitlines() if re.match(r"\d+ ", line)]
    check("/proc/procs has the documented format",
          header in t and len(rows) >= 6 and
          all(re.fullmatch(r"\d+ \d+ 0 [1-9]\d* (\d+ ){6}\d+ 1 0 (-|[a-z0-9-]+) [a-z0-9-]+ /.+", r) for r in rows), t)
    for pid in re.findall(r"^(\d+) \d+ \d+", t, re.M):
        run("kill " + pid)
    t = until("cat /proc/procs", lambda text: "/system/apps/" not in text)
    check("all processes gone after kill", "/system/apps/" not in t, t)
    settle(before)
    after = pages_unheld()
    check(f"page pool is back to where it was ({before} kB -> {after} kB)", before > 0 and after == before)
    after_part1 = pages_unheld()

    # ---- pipelines carry data byte for byte ----
    t = run("chello gen /tmp/rnd.bin 1048576", 120)
    m = re.search(r"gen: 1048576 bytes, checksum ([0-9a-f]{16})", t)
    want = m.group(1) if m else "?"
    t = run("cat /tmp/rnd.bin | chello sum", 600)
    check("1 MB of random bytes (0x00, 0x03, 0x0a among them) through a pipe into a program",
          f"sum: 1048576 bytes, checksum {want}" in t, t[-400:])
    t = run("chello gen - 300000 | chello sum", 300)
    m = re.search(r"gen: 300000 bytes, checksum ([0-9a-f]{16})", t)
    check("a program writes binary data into a pipe unchanged",
          bool(m) and f"sum: 300000 bytes, checksum {m.group(1)}" in t, t[-400:])
    t = run("chello spew | head -n 2", 60)
    check("a writer whose reader has gone is ended", len([x for x in t.splitlines() if x.startswith("spew")]) == 2, t[-300:])
    t = until("cat /proc/procs", lambda text: "chello" not in text, 20)
    check("no pipeline stage is left behind", "chello" not in t, t)
    run("rm /tmp/rnd.bin")

    # ---- arguments ----
    def windows_of_chello(text):
        return re.findall(r"^(?:\d+ ){10}(\d+) .* chello /", text, re.M)

    run("chello window 6000 &")
    t = until("cat /proc/procs", lambda text: windows_of_chello(text) == ["1"], 30)
    check("a sleeping program with an open window shows WINDOWS 1", windows_of_chello(t) == ["1"], t)
    t = until("cat /proc/procs", lambda text: windows_of_chello(text) == ["0"], 30)
    check("and 0 once it has closed it", windows_of_chello(t) == ["0"], t)
    until("cat /proc/procs", lambda text: "chello" not in text, 30)
    t = run("chello private", 60)
    m = re.search(r"private: (\d+) (\d+) (\d+) (\d+) rss (\d+) (\d+) (\d+) (\d+) surface (\d+)", t)
    start, filled, window, closed, *rss, surface = map(int, m.groups()) if m else [0] * 9
    check("PRIVATE_KB rises by the 8 MB a program touches", 8192 <= filled - start <= 8192 + 64, t)
    check("PRIVATE_KB counts the pixels of a window, and drops them when it is closed",
          surface <= window - filled <= surface + 64 and 0 <= window - closed - surface <= 64, t)
    check("PRIVATE_KB is never above RSS_KB (the program's image and the fonts are not private)",
          bool(m) and all(a < b for a, b in zip((start, filled, window, closed), rss)), t)
    t = run("chello args 1 2 3 4 5 6 7 8 9")
    check("nine arguments arrive", "9 arguments" in t, t)
    if amd64:                                     # the calls of x86-64 alone (arch/x86_64/compat.c)
        t = run("oldcalls", 90)
        check("the old x86-64 calls", "oldcalls: all passed" in t, t)
    t = run("proctest e2big")
    check("too many arguments are refused, not cut (-E2BIG)", "257 arguments give -7 and -7" in t, t)

    # ---- starting processes from the kernel, and how they ended ----
    for case, want in (("hello", "wait 0 reason normal code 0"), ("exit7", "wait 0 reason normal code 7"),
                       ("fault", "wait 0 reason fault code 139 addr 0x0000000000000000"),
                       ("kill", "wait 0 reason killed code 137"), ("limit", "wait 0 reason limit code 139"),
                       ("nostart", "wait 0 reason nostart code 2")):
        t = run("proctest " + case, 90)
        check(f"proc_spawn and task_wait: {case}", want in t, t)
    t = run("proctest limit", 90)
    check("the memory limit is logged where the process ends", "memory limit of 8 MB reached, ending it" in t, t)
    t = run("proctest nogid")
    check("a uid without a gid is refused", "wait 0 reason nostart code 22" in t, t)
    t = run("proctest start", 60)
    check("start parameters: output file, environment, working directory",
          "C3_TEST=from-the-starter cwd=/tmp uid=0" in t and "file has" in t, t)
    t = run("proctest waiters", 60)
    check("a killed waiter gives its table entry back",
          "table full -2, after the waiters were killed -1, end 0 reason killed" in t, t)
    t = run("proctest full", 90)
    check("proc_spawn finds room when dead tasks fill the table", "wait 0 reason normal code 0" in t and "dead tasks fill" in t, t)

    t = run("proctest fullbg", 90)
    check("a background job finds room when dead tasks fill the table", "background job started" in t and "dead tasks fill" in t, t)
    t = run("proctest race", 120)
    check("300 tasks waited for while they end: no wake-up is lost", "300 of 300 short tasks waited for" in t, t)
    t = run("proctest stale", 60)
    check("a stale serial kills and finds nothing; an essential task stays",
          "same slot 1, stale kill -1 wait -2, other alive 1, own kill 0, essential -2" in t, t)
    t = run("proctest host", 60)
    check("a task that ran a process and is killed later records the kill", "host 1 wait 0 reason killed code 137" in t, t)

    t = run("proctest exitkill", 600)
    m = re.search(r"(\d+) kills of \d+ hit a process that was ending, pages lost in 0 rounds", t)
    check("kills of processes while they end: each is torn down once, no page is lost",
          bool(m) and m.group(1) == "30" and "free of a free page" not in t, t[-1500:])

    # ---- programs as other toolchains make them: static-PIE, the auxiliary vector ----
    free_pie = pages_unheld()
    one, two = run("pietest", 60), run("pietest", 60)
    check("a static-PIE program starts from its auxiliary vector, relocates, has TLS and RELRO",
          "pietest: all passed" in one and "pietest: all passed" in two, one + two)
    bases = re.findall(r"pietest: base ([0-9a-f]{16})", one + two)
    check("it is loaded somewhere else each time", len(bases) == 2 and bases[0] != bases[1], str(bases))
    check("a missing system call is logged once", (one + two).count("system call 999 is not implemented") == 1, one + two)
    # segments aligned to more than the 64 KB step between two places
    one, two = run("pie2mib", 60), run("pie2mib", 60)
    check("a static-PIE program with 2 MB segments runs, at a multiple of 2 MB",
          "pietest: all passed" in one and "pietest: all passed" in two, one + two)
    t = run("pie128m", 60)
    check("and one with 128 MB segments", "pietest: all passed" in t, t)
    t = run("lowexec")
    check("a program linked at 1 MB is refused, and why", "linked below the place programs are loaded" in t, t)
    t = run("lowfix", 60)
    check("a program linked at 2 MB runs there, with its heap and fork()", "lowfix: all passed" in t, t)
    t = run("needsinterp")
    check("a system app that names a dynamic linker is refused, and why", "cannot name a dynamic linker" in t, t)
    check("loading them leaves no page behind", pages_unheld() == free_pie)

    # ---- a system program with a dynamic linker from outside (user/tests/loadertest.c, testloader.c) ----
    t = run("loadertest", 120)
    check("a system program runs an outside dynamic linker only with every right taken and a yes, from files that"
          " are root's alone", "loadertest: all passed" in t and "FAIL" not in t, t)
    said = dict(re.findall(r"case: ([a-z ]+?)\r*\n(.*?)(?=case: |loadertest:|\Z)", t, re.S))
    errors = {"hook no": 13, "mask incomplete": 8, "no mask": 8, "wrong owner": 13, "writable loader": 13,
              "writable folder": 13, "missing": 2}
    wrong = {c: said.get(c) for c, e in errors.items() if "cannot start (error %d)" % e not in said.get(c, "")}
    check("each refusal has its error: not there, not allowed, not a program", not wrong, str(wrong))

    # ---- local IPC (user/tests/ipctest.c) ----
    t = run("ipctest", 300)
    check("socket pairs: data, limits, another process", "ipctest: all passed" in t, t)
    # ---- signals (user/tests/sigtest.c) ----
    t = run("sigtest", 300)
    check("signals: handlers, masks, waits, faults, a hostile frame", "sigtest: all passed" in t, t)
    # ---- fork (user/tests/forktest.c) ----
    t = run("forktest", 600)
    check("fork: copies on write, descriptors and signals, threads, memory returned", "forktest: all passed" in t,
          t[-1500:])

    # ---- process groups and Ctrl-C (user/tests/pgrptest.c) ----
    t = run("pgrptest", 300)
    check("process groups: inherit, lead, join, signal a group, hand the terminal on", "pgrptest: all passed" in t,
          "\n".join(x for x in t.splitlines() if "  ok" not in x))

    def interrupted(line, keys=b"\x03"):
        """Run line, type Ctrl-C (keys) once it waits, and give what was printed up to the next prompt."""
        start = len(out)
        qemu.stdin.write((line + "\r").encode())
        qemu.stdin.flush()
        wait_for("pgrptest: waiting", 60, start)
        time.sleep(1)
        qemu.stdin.write(keys)
        qemu.stdin.flush()
        time.sleep(3)
        return out[start:].decode(errors="replace") + run("echo back-$((6*7))")

    t = interrupted("pgrptest fg")
    check("Ctrl-C ends the foreground group and not the program that handed it the terminal",
          "child ended by 2, I go on" in t and "back-42" in t, t)
    t = interrupted("pgrptest fg", b"\x03\x03\x03")
    check("nor does a Ctrl-C typed again before that program has the terminal back", "I go on" in t and "back-42" in t, t)
    t = interrupted("pgrptest gone")
    check("nor one while the foreground group has ended", "terminal back 0, I go on" in t and "back-42" in t, t)
    t = interrupted("pgrptest stuck")
    check("but it ends a program that does not ignore SIGINT", "I go on" not in t and "back-42" in t, t)
    # a number whose leader has ended is not free: a user who holds many leaves the slots kept for root
    run("proctest holdgroups > /tmp/hold &")
    t = until("cat /tmp/hold", lambda text: "holding" in text, 90)
    n = re.search(r"holding (\d+) numbers", t)
    t += run("chello args 1 2; pgrptest end && echo root-$((6*7))")
    check("a user who holds the numbers of ended group leaders cannot keep root from starting programs",
          bool(n) and int(n.group(1)) > 20 and "2 arguments" in t and "root-42" in t, t)
    until("cat /proc/procs", lambda text: "pgrptest" not in text, 60)
    run("rm /tmp/hold")
    t = interrupted("pgrptest script")
    check("Ctrl-C ends a program whose own group has the terminal, and its children",
          "not reached" not in t and "back-42" in t and "pgrptest" not in run("cat /proc/procs"), t)
    # ---- named pipes (user/tests/fifotest.c) ----
    t = run("fifotest", 300)
    check("named pipes: blocking and non-blocking open, data, kill during open", "fifotest: all passed" in t,
          "\n".join(x for x in t.splitlines() if "  ok" not in x))
    # ---- fork bombs in installed apps: an app has its limit, and slots stay for the system ----
    free_bomb = pages_unheld()
    ids = [f"bomb{n}" for n in range(1, 6)]
    for i in ids:
        run(f"sandbox install forktest {i} Bomb")

    def bombs(started, seconds):
        """Run these apps' bombs side by side: what each says it made, after all have ended."""
        for n, i in enumerate(started):
            run(f"/data/apps/{i}/app.elf bomb {seconds * 1000} > /tmp/bomb{n} &")
        during = run("sleep 5; chello args 1 2; forktest exit && echo system-$((6*7)); cat /proc/procs", 120)
        until("cat /proc/procs", lambda text: "/data/apps/bomb" not in text, seconds + 90)
        said = run("cat " + " ".join(f"/tmp/bomb{n}" for n in range(len(started))))
        return during, [int(x) for x in re.findall(r"bomb: (\d+) processes made", said)]

    during, made = bombs(["bomb1", "bomb1"], 20)
    check("two fork bombs of one app are held to 24 processes together", len(made) == 2 and sum(made) == 24, str(made))
    check("and the system still starts programs", "2 arguments" in during and "system-42" in during, during[-1500:])
    during, made = bombs(ids, 30)
    check("fork bombs of five apps leave slots to the system",
          len(made) == 5 and max(made) <= 24 and sum(made) < 104 and "2 arguments" in during and "system-42" in during,
          f"{made} {during[-1500:]}")
    for n, i in enumerate(ids):
        run(f"rm /data/apps/{i}/app.elf /data/apps/{i}/pkg.info /tmp/bomb{n}; rmdir /data/apps/{i}")
    settle(free_bomb)
    check("the bombs leave no page behind", pages_unheld() == free_bomb, f"{free_bomb} {pages_unheld()}")

    # ---- vfork and execve (user/tests/vforktest.c) ----
    t = run("vforktest", 600)
    check("vfork and execve: posix_spawn's way, failures, kills, threads", "vforktest: all passed" in t,
          "\n".join(x for x in t.splitlines() if "  ok" not in x))
    t = run("cat /proc/meminfo")
    check("meminfo says what a program can still take", re.search(r"MemAvailable:\s+[1-9]\d* kB", t), t)

    # ---- /proc/self/maps (user/tests/mapstest.c) ----
    t = run("mapstest", 180)
    check("/proc/self/maps: the stack, mapped files, 1500 ranges", "mapstest: all passed" in t,
          "\n".join(x for x in t.splitlines() if "  ok" not in x))
    # ---- the scheduling calls (user/tests/schedtest.c) ----
    t = run("schedtest", 120)
    check("scheduling calls: attributes, policies, nice, affinity, threads", "schedtest: all passed" in t,
          "\n".join(x for x in t.splitlines() if "  ok" not in x))
    # ---- timerfd (user/tests/timertest.c) ----
    t = run("timertest", 120)
    check("timerfd with read, ppoll and epoll", "timertest: all passed" in t, t)
    # ---- file locks and folder descriptors (user/tests/locktest.c) ----
    t = run("locktest", 120)
    check("record locks, flock, paths from a folder descriptor", "locktest: all passed" in t, t)
    # a task of low priority is made by a "cpu = low" service: it must not keep the file system's lock
    run("mkdir -p /etc/services.d")
    run("echo exec = locktest > /etc/services.d/locklow.svc")
    for line in ("args = lowread", "cpu = low", "restart = never"):
        run(f"echo {line} >> /etc/services.d/locklow.svc")
    run("service reload")
    run("service start locklow")
    t = run("locktest low", 120)
    check("a task of low priority does not keep the file system's lock",
          "  ok   a task of low priority" in t, t)
    t = until("service log locklow", lambda text: "the low reader read" in text, 60)
    check("the low priority reader did run beside it", re.search(r"the low reader read [1-9]", t), t)
    run("rm /etc/services.d/locklow.svc")
    run("service reload")
    t = run("dmesg", 30)
    check("no system call touched user memory while holding the names lock", "BUG: system call" not in t, t)
    # ---- threads and futex (user/tests/threadtest.c) ----
    free_threads = pages_unheld()
    t = run("threadtest", 600)
    check("threads and futex at the level of the system calls", "threadtest: all passed" in t,
          "\n".join(x for x in t.splitlines() if "  ok" not in x))
    settle(free_threads)
    check("threads leave no page behind", pages_unheld() == free_threads, f"{free_threads} {pages_unheld()}")
    # ---- the threads of the C library (user/tests/threadlibtest.c) ----
    t = run("threadlibtest", 300)
    check("threads, mutex, condition variable, once, errno and the heap", "threadlibtest: all passed" in t,
          "\n".join(x for x in t.splitlines() if "  ok" not in x))
    t = run("threadlibtest exit && echo ended-$((6*7))", 120)
    check("a process ends while its threads work and wait", "ended-42" in t, t)
    settle(free_threads)
    check("the library's threads leave no page behind", pages_unheld() == free_threads, f"{free_threads} {pages_unheld()}")

    # ---- mapped files (user/tests/maptest.c) ----
    free_maps = pages_unheld()
    t = run("maptest", 300)
    check("private mappings of files", "maptest: all passed" in t, "\n".join(x for x in t.splitlines() if "  ok" not in x))
    # cached pages that nobody maps count as free; a removed file's go with the next round of the flush task
    settle(free_maps)
    check("mapped files leave no page behind", pages_unheld() == free_maps, f"{free_maps} {pages_unheld()}")

    t = run("maptest restrict && echo restriction-$((6*7))", 60)
    check("writable and executable memory blocks a restriction", "restriction-42" in t and "FAIL" not in t, t)
    start = len(out)
    qemu.stdin.write(b"maptest dirty &\r")
    qemu.stdin.flush()
    deadline = time.time() + 120
    while not (m := re.search(r"maptest: written by (\d+)\.", out[start:].decode(errors="replace"))) and time.time() < deadline:
        time.sleep(0.1)
    time.sleep(0.3)                                     # in the middle of one msync() or another
    t = run("maptest other", 120)
    check("fsync() of one file from two processes", "second process answered" in t, t)
    run(f"kill {m.group(1) if m else 0}")
    time.sleep(1)
    check("the process that was writing is gone", "maptest" not in run("cat /proc/procs"), run("cat /proc/procs"))
    t = run("maptest verify", 120)
    check("a kill during msync() loses nothing that was written", "maptest: 0 pages did not reach" in t, t)
    t = run("maptest hog", 300)
    check("a program cannot empty the page pool through a mapped file", "out of memory" in t and "all of it" not in t, t)
    run("rm /tmp/maphog")
    settle(free_maps)
    check("and its pages come back", pages_unheld() == free_maps, f"{free_maps} {pages_unheld()}")

    # A program of the user's that stops just short of its limit keeps its memory: what is left is the system's
    start = len(out)
    qemu.stdin.write(b"maptest hoard &\r")
    qemu.stdin.flush()
    held = wait_for("maptest: hoards", 600, start)
    time.sleep(1)
    free = pages_free()
    check(f"a program takes what it may and keeps it ({free} kB left)", held and 4096 < free < 72000,
          out[start:].decode(errors="replace")[-600:])
    check("a small program runs beside it", "Hello, beside!" in run("chello beside", 60))
    run("taskmgr &", 60)
    t = run("cat /proc/procs", 60)
    check("and the Task Manager starts", "/system/apps/taskmgr" in t and "maptest" in t, t)
    for name in ("maptest", "taskmgr"):
        for pid in re.findall(r"^(\d+) .*/system/apps/" + name + r"\b", t, re.M):
            run("kill " + pid)
    until("cat /proc/procs", lambda text: "maptest" not in text and "taskmgr" not in text, 20)
    settle(free_maps)
    check("its memory comes back when it is closed", pages_unheld() == free_maps, f"{free_maps} {pages_unheld()}")

    if linux_probe:
        run("update fetch linux-probe /tmp/linux-probe", 120)
        run("chmod 755 /tmp/linux-probe")
        start = len(out)
        t = run('/tmp/linux-probe one "two words"', 120)
        check("an unmodified Linux program with std (static-PIE, musl) runs", "linux-probe: all passed" in t, t)
        missing = re.findall(rb"\[proc\] \S+: system call \d+ is not implemented", bytes(out[start:]))
        print("     system calls it asked for and MeoOS lacks: " +
              (", ".join(m.decode().rsplit("call ", 1)[1].split()[0] for m in missing) or "none"))
    else:
        print("skip an unmodified Linux program with std: " + no_probe)

    # ---- waiting for several things: ppoll, eventfd2, the window descriptor ----
    free_poll = pages_unheld()
    t = run("polltest", 180)
    check("ppoll, eventfd2 and the window descriptor", "polltest: all passed" in t, t)
    t = run("polltest storm", 300)
    check("10000 quick wake-ups, none lost", "polltest storm: all passed" in t, t)
    t = run("pollslot", 900)
    check("a task killed in ppoll or epoll leaves nothing that wakes the next user of its slot",
          "pollslot: all passed" in t, t)
    start = len(out)
    qemu.stdin.write(b"polltest tty\r")
    qemu.stdin.flush()
    wait_for("waiting for a key", 30, start)
    time.sleep(0.5)
    t = run("x", 60)
    check("a typed key wakes a poll on the terminal", "polltest tty: all passed" in t, t)
    settle(free_poll)
    check("polling leaves no page behind", pages_unheld() == free_poll)

    # ---- a descriptor follows the mode of its open, for an ordinary user ----
    run("echo original > /tmp/fdmode-root")
    t = run("proctest fdmode", 60)
    check("read-only and write-only descriptors, O_TRUNC and O_APPEND without write permission",
          "fdmode: all passed (uid 1000)" in t, t)
    t = run("cat /tmp/fdmode-root")
    check("the file of another user is unchanged", "original" in t, t)
    run("rm /tmp/fdmode-root")
    t = run("proctest heap")
    check("the kernel heap refuses sizes that would wrap", "8 of 8 refused, block kept, heap works" in t, t)

    for mode in ("hang", "block"):
        t = run("proctest forceclose " + mode, 120)
        check(f"force close ends the whole process: {mode}",
              "clicked 1, alive after one 1, wait 0 reason killed, window left 0" in t, t)
    t = run("chello sleep 60000 &")
    m = re.search(r"\[(\d+)\]", t)
    t = run("chello endtask " + (m.group(1) if m else "0"))
    check("a task is ended by pid and serial", "serial known 1, wrong serial -1, right serial 0" in t, t)

    # ---- programs that start programs: pipe2, C3_spawn, wait4 ----
    free_before = pages_unheld()
    for case in ("copy", "slow", "blocked", "epipe", "status", "many", "limit", "fds", "shared", "noperm"):
        t = run("spawntest " + case, 600)
        check("spawn and pipes: " + case, f"{case}: all passed" in t, t)
    t = run("spawnprobe", 120)
    check("c3apps::process (Command, Child, pipes)", "spawnprobe: all passed" in t, t)
    run("spawntest orphan")
    t = until("cat /proc/procs", lambda text: "chello" not in text, 20)
    check("children end with a parent that ends", "chello" not in t, t)
    t = run("spawntest parent &")
    m = re.search(r"\[(\d+)\]", t)
    until("cat /proc/procs", lambda text: text.count("chello") == 2, 20)
    run("kill " + (m.group(1) if m else "0"))
    t = until("cat /proc/procs", lambda text: "chello" not in text and "spawntest" not in text, 20)
    check("children end with a parent that is killed", "chello" not in t, t)
    settle(free_before)
    after = pages_unheld()
    check(f"no page and no task stays behind ({free_before} kB -> {after} kB)",
          after == free_before and "spawntest" not in run("cat /proc/tasks"))

    # ---- the kernel stack of a task that "cmd &" made (docs/system/shell.md) ----
    # An installed app with the longest id, started by its path: the path is longer than any first word the shell
    # keeps, and the task that becomes the process still has the 16 KB of a process. Only the files of the install
    # are needed here (chello sleeps without any permission).
    long_id = "long-id-" + "x" * 23
    app = f"/data/apps/{long_id}/app.elf"
    run(f"sandbox install chello {long_id} Long Id")
    # The second look is delayed, and in the same line: the sandbox logs a message when the program starts.
    for name, line in (("alone", "{} &"), ("from a script", "sh -c 'cd /; {}' &")):
        t = run(line.format(app + " sleep 6000") + " sleep 2; cat /proc/tasks")
        m = re.search(r"^\[(\d+)\]", t, re.M)
        pid = m.group(1) if m else "-1"
        row = rf"^{pid} +\d+ +\d+ +\d+ +(\d+) "
        check("an app started by a long path has a process's stack, " + name, re.findall(row, t, re.M) == ["16384"], t)
        until("cat /proc/tasks", lambda text: not re.search(row, text, re.M), 30)
    run(f"rm {app} /data/apps/{long_id}/pkg.info; rmdir /data/apps/{long_id}; cd /root")

    # "su" in a pipeline runs its shell in the stage's task: it needs the stack of a shell
    start = len(out)
    qemu.stdin.write(b"echo 'cat /proc/tasks' | su; echo su-''done\r")
    qemu.stdin.flush()
    wait_for("su-done", 30, start)
    t = out[start:].decode(errors="replace")
    stacks = re.findall(r"^\d+ +\d+ +\d+ +\d+ +(\d+) +\d+ +su ", t, re.M)
    check("su at the end of a pipeline has a shell's stack", stacks == ["16384"], t)

    # ---- what a program start remembers is never stale ----
    def passwd(line):
        """Replace ghost's line of the user database (None: take it out), as an editor would: by a rename."""
        run("grep -v 'ghost:x:' /etc/passwd > /tmp/passwd.new")
        if line:
            run(f"echo '{line}' >> /tmp/passwd.new")
        run("mv /tmp/passwd.new /etc/passwd")

    def as_user(uid, name):
        return run(f"proctest as {uid} {name}")

    check("an unknown user has no home", "HOME=/ cwd" in as_user(4242, "HOME"))
    run("mkdir /tmp/ghost && chmod 777 /tmp/ghost")
    run("mkdir /tmp/ghost2 && chmod 777 /tmp/ghost2")
    run("echo 'ghost:x:4242:4242::/tmp/ghost:' >> /etc/passwd")
    t = as_user(4242, "HOME")
    check("a user added since the last start is found", "HOME=/tmp/ghost " in t, t)
    passwd("ghost:x:4242:4242::/tmp/ghost2:")
    t = as_user(4242, "HOME")
    check("a home changed by replacing the file is seen", "HOME=/tmp/ghost2" in t, t)
    run("cp /etc/passwd /tmp/passwd.new && grep -v 'ghost:x:' /tmp/passwd.new > /etc/passwd")
    run("echo 'ghost:x:4242:4242::/tmp/ghost:' >> /etc/passwd")
    t = as_user(4242, "HOME")
    check("a home changed by writing into the file is seen", "HOME=/tmp/ghost " in t, t)
    t = as_user(4242, "XDG_CACHE_HOME")
    check("the cache folder is below the app's data folder", "XDG_CACHE_HOME=/tmp/ghost/.appdata/chello/cache " in t, t)
    as_user(4242, "C3_APPDATA")
    run("rm -r /tmp/ghost/.appdata")
    as_user(4242, "C3_APPDATA")
    t = run("ls /tmp/ghost/.appdata")
    check("a data folder removed since the last start is made again", "chello" in t, t)
    run("mv /tmp/ghost/.appdata /tmp/ghost/.old")
    as_user(4242, "C3_APPDATA")
    t = run("ls /tmp/ghost/.appdata")
    check("a data folder renamed away since the last start is made again", "chello" in t, t)
    run("echo 'ghost2:x:4243:4243::/tmp/ghost2:' >> /etc/passwd")
    one, two = as_user(4242, "C3_APPDATA"), as_user(4243, "C3_APPDATA")
    check("two users running the same app get their own folders",
          "C3_APPDATA=/tmp/ghost/.appdata/chello" in one and "C3_APPDATA=/tmp/ghost2/.appdata/chello" in two
          and "4243" in run("ls -l /tmp/ghost2/.appdata") + two, one + two)
    run("grep -v 'ghost2:x:' /etc/passwd > /tmp/passwd.new && mv /tmp/passwd.new /etc/passwd")
    passwd(None)
    t = as_user(4242, "HOME")
    check("a deleted user is forgotten", "HOME=/ cwd" in t, t)
    run("useradd cachesu")
    seen = []
    for _ in range(2):                      # twice: the second start is served from what is remembered
        start = len(out)
        qemu.stdin.write(b"su cachesu\r")
        qemu.stdin.flush()
        wait_for("cachesu@", 15, start)
        qemu.stdin.write(b"chello env HOME\r")
        qemu.stdin.flush()
        seen.append(wait_for("HOME=/home/cachesu", 30, start) and wait_for("uid=", 10, start))
        time.sleep(0.5)
        run("exit")
    t = run("chello env HOME")
    check("su starts programs with that user's home, and root's own afterwards",
          all(seen) and "HOME=/root " in t, t)
    uid = re.search(r"cachesu:x:(\d+):", run("grep cachesu /etc/passwd"))
    start = len(out)
    qemu.stdin.write(b"su cachesu\r")
    qemu.stdin.flush()
    wait_for("cachesu@", 15, start)
    start = len(out)
    qemu.stdin.write(b"cat /proc/tasks\r")
    qemu.stdin.flush()
    wait_for("cachesu@", 15, start)
    t = out[start:].decode(errors="replace")
    run("exit")
    owners = {p[9] for p in (line.split() for line in t.splitlines()) if len(p) == 10 and p[0].isdigit()}
    check("/proc/tasks ends each line with the owner of the task",
          "SERIAL UID" in t and bool(uid) and {"0", uid.group(1)} <= owners, t)
    run("userdel cachesu")
    run("rm -r /tmp/ghost /tmp/ghost2")

    t = run("proctest killcheck", 60)
    check("a user ends an own process, not another user's and not an essential task",
          "killcheck: uid 1000 own 0 other -1 essential -16" in t and "own wait 0 reason killed, other alive 1" in t, t)

    # ---- library calls ----
    t = run("hellogui files", 30)
    check("fs::File: append, seek, read at a position, sync", "file test passed" in t, t)
    t = run("chello settings")
    m = re.search(r"(\d+) settings keys, (\d+) of them ui", t)
    check("settings keys can be enumerated", bool(m) and int(m.group(1)) > 5 and int(m.group(2)) > 0, t)
    t = run("chello env HOME")
    check("HOME, working directory and user id of a program", "HOME=/root cwd=/root uid=0" in t, t)

    a, b = run("chello muted"), run("settings set notify.mute.chello 1") and run("chello muted")
    c = run("chello muted taskmgr")
    run("settings set notify.mute.chello 0")
    check("a program asks for its own mute state without naming itself", "muted: 0" in a and "muted: 1" in b and "muted: 0" in c, a + b + c)

    # ---- a task killed in the middle of file writes leaves the file system usable ----
    # (a kill is postponed while the task is inside a file operation; before that rule the lock stayed taken
    # and the console froze: run() fails this test with "no prompt" if that ever comes back)
    import random
    rnd, bad = random.Random(1), ""
    run("echo 'while true; do echo 0123456789abcdef >> /tmp/churn.dat; done' > /tmp/loop.sh")
    for i in range(30):
        shell_job = i % 3 == 2      # every third round the writer is a script of the shell itself
        t = run("sh /tmp/loop.sh &" if shell_job else "chello churn /tmp/churn.dat &")
        m = re.search(r"\[(\d+)\]", t)
        time.sleep(rnd.uniform(0.02, 0.5))
        t = run("kill " + (m.group(1) if m else "0"))
        t += run("echo alive-%d > /tmp/after.txt" % i) + run("cat /tmp/after.txt") + run("rm /tmp/after.txt") + run("rm -f /tmp/churn.dat")
        if not m or ("alive-%d" % i) not in t or "rror" in t or "cannot" in t:
            bad += "round %d: %s\n" % (i, t)
    run("rm /tmp/loop.sh")
    check("30 kills in the middle of file writes: the file system keeps working", not bad, bad[-600:])
    until("cat /proc/procs", lambda text: "chello" not in text, 20)

    # ---- nothing of an ended process shows up in another ----
    run("chello stain 40", 120)
    t = run("chello clean 40", 120)
    check("fresh memory holds nothing of a process that ended", "looked at 40 MB of fresh memory: 0 words that are not zero" in t, t)

    # ---- the settings file is closed to other users ----
    run("settings set ui.dark 1")
    run("settings set ui.dark 0")
    t = until("ls -l /etc/settings.conf", lambda text: "rw-------" in text, 10)
    check("/etc/settings.conf is root's with mode 0600", "rw-------" in t and "root" in t, t)

    until("cat /proc/procs", lambda text: "/system/apps/" not in text, 20)
    settle(after_part1)
    end_free = pages_unheld()
    check(f"page pool unchanged by these tests ({after_part1} kB -> {end_free} kB)", end_free == after_part1)
    check("no page was ever freed twice", b"free of a free page" not in out)
    t = run("chello after-all-that")
    check("system still works", "Hello, after-all-that!" in t, t)
    start = len(out)                                    # last: a write to a freed page must stop the kernel
    qemu.stdin.write(b"proctest pagedamage\r")
    qemu.stdin.flush()
    check("a damaged free list is noticed and stops the kernel",
          wait_for("free list damaged at page", 30, start) and b"was not noticed" not in out[start:],
          out[start:].decode(errors="replace")[-400:])
except TimeoutError as e:                # the console stopped answering: nothing after it can be trusted
    check("console answers", False, str(e))
finally:
    qemu.kill()
    os.unlink(disk.name)
    log = os.path.join(build, "proc-test.log")
    with open(log, "wb") as f:
        f.write(out)
print(f"FAILED (console log: {log})" if failed else "all process tests passed")
sys.exit(1 if failed else 0)
