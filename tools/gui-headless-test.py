#!/usr/bin/env python3
"""Regression test of the window API when there is no display server (docs/graphics/gui.md, "Without a display").

usage: tools/gui-headless-test.py [build directory] [--display] [--waitrace] [--only <call>] [--log file]
       (default build directory: build-arm64; needs `make BUILD=<dir>` first)

Boots the kernel in QEMU without a framebuffer, so the display server never starts, logs in on the serial
console and runs `gtest api`: every call of sdk/include/win.h that takes a window id, with an id that is not a
window, and the clipboard calls from a task that owns no window. Each call must return its error value at
once. Then it starts a GUI app (which must say "no display" and end) and checks that the shell still
answers, that the machine did not restart and that no task faulted.

--display  boot with the framebuffer and the input devices instead: the same calls must behave the same
           way next to a running display server, and a GUI app must start.
--waitrace with --display, on an image built with SOC_CFLAGS=-DWIN_WAIT_TEST: also run `gtest waitrace`, which
           destroys windows while tasks are about to sleep or asleep in win_wait, kills a sleeping one and
           adds one too many; no task may be left asleep and no window slot lost (docs/graphics/gui.md, "Waiting for
           events").
--only     run one check of `gtest api` (a function name such as win_wait) instead of all of them.
--log      write everything the serial console printed to this file.

Uses no network and no ports. The disk image is a fresh file in the build directory, removed at the end."""
import os
import subprocess
import sys
import threading
import time

argv = sys.argv[1:]


def option(name):
    """Remove "--name value" from the arguments and return the value, or None."""
    if name not in argv:
        return None
    i = argv.index(name)
    value = argv[i + 1]
    del argv[i:i + 2]
    return value


only = option("--only")
log = option("--log")
display = "--display" in argv
waitrace = "--waitrace" in argv
args = [a for a in argv if not a.startswith("--")]
build = args[0] if args else "build-arm64"

BOOT_BANNER = "[boot] reset reason:"                # printed once per boot: a second one is a restart
FAULT_MARKS = ("*** EXCEPTION", "task killed", "stack overflow", "has not yielded", "[crash]", "WATCHDOG")

disk = os.path.join(build, "gui-headless-test-disk.img")
with open(disk, "wb") as f:
    f.truncate(64 << 20)
devices = ["-device", "ramfb", "-device", "virtio-keyboard-device", "-device", "virtio-tablet-device"] if display else []
qemu = subprocess.Popen(
    ["qemu-system-aarch64", "-M", "virt,gic-version=2", "-cpu", "cortex-a57", "-smp", os.environ.get("QEMU_SMP", "2"), "-m", "128M",
     "-kernel", os.path.join(build, "c3os.elf"), *devices, "-global", "virtio-mmio.force-legacy=false",
     "-drive", f"file={disk},if=none,format=raw,id=hd0", "-device", "virtio-blk-device,drive=hd0",
     "-nic", "none", "-device", "virtio-rng-device",
     "-display", "none", "-serial", "stdio", "-monitor", "none"],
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


def send(text):
    qemu.stdin.write(text.encode())
    qemu.stdin.flush()


def run(cmd, seconds=20, user="root"):
    """Type a command and return what it printed up to the next prompt, and whether the prompt came back."""
    start = len(out)
    send(cmd + "\r")
    end = time.time() + seconds
    while time.time() < end:
        text = out[start:].decode(errors="replace")
        if text.count(user + "@meoos") >= 1 and text.rstrip().endswith("#" if user == "root" else "$"):
            return text, True
        time.sleep(0.05)
    return out[start:].decode(errors="replace"), False


failed = 0


def check(name, ok, detail=""):
    global failed
    print(("ok   " if ok else "FAIL ") + name + (("\n     " + detail.strip().replace("\n", "\n     ")) if not ok and detail else ""))
    failed += 0 if ok else 1


try:
    check("boot", wait_for("login:", 30), out.decode(errors="replace")[-400:])
    if display:
        check("the display server started", wait_for("[gui] ", 10) and b"display, " in out, out.decode(errors="replace")[-400:])
    else:
        check("the display server did not start (no framebuffer)", wait_for("[gui] no display", 10),
              out.decode(errors="replace")[-400:])
    send("root\r")
    check("login", wait_for("root@meoos", 10))
    time.sleep(0.5)

    t, back = run("gtest api" + (" " + only if only else ""), 15)
    check("gtest api: the prompt comes back", back, t)
    check("gtest api: display " + ("yes" if display else "no"), ("display yes" if display else "display no") in t, t)
    if only:
        check(f"gtest api: {only} returns its error value", f"{only} ok" in t and "1 checks, 0 failed" in t, t)
    else:
        check("gtest api: the clipboard calls return -1", all(f"win_clip_{c} ok" in t for c in ("get", "size", "set")), t)
        check("gtest api: every call returns its error value", " checks, 0 failed" in t and "FAILED" not in t, t)

    if back:                                            # after a call that never returned there is no shell to type to
        if display:
            t, back = run("hellogui &", 10)
            time.sleep(1.5)
            t, back = run("ps", 10)
            check("a GUI app starts (hellogui in ps)", back and "hellogui" in t.split("ps", 1)[-1], t)
            # windows are told of a theme change only in a signed in, unlocked session
            run("useradd tester", 10)
            run("session login tester -n", 10)
            t, back = run("gtest theme", 30)
            check("gtest theme: WIN_EV_THEME once per change, to both windows",
                  back and "theme: all ok" in t and "FAIL" not in t, t)
            # root is not the signed-in user: told nothing. Then the test proper, as the signed-in user.
            t, back = run("gtest winlist other", 30)
            check("gtest winlist other: another user is told nothing", back and "winlist other: all ok" in t, t)
            run("su tester", 10, "tester")
            t, back = run("gtest winlist", 30, "tester")
            check("gtest winlist: the list of open windows and its event",
                  back and "winlist: all ok" in t and "FAIL" not in t, t)
            t, back = run("gtest thumbs", 30, "tester")
            check("gtest thumbs: pictures and private windows", back and "thumbs: all ok" in t and "FAIL" not in t, t)
            run("exit", 10)          # back to root
            if waitrace:
                t, back = run("gtest waitrace", 20)
                check("gtest waitrace: every waiter returns, no window slot is lost",
                      back and "waitrace: all ok" in t and "FAILED" not in t, t)
        else:
            t, back = run("hellogui", 10)
            check("a GUI app says there is no display and ends", back and "no display" in t, t)
        t, back = run("echo still-$((40 + 2))", 10)
        check("the shell still answers", back and "still-42" in t, t)

    time.sleep(1)
    text = out.decode(errors="replace")
    check("no restart", text.count(BOOT_BANNER) == 1, f"{text.count(BOOT_BANNER)} boot banners\n" + text[-600:])
    marks = [m for m in FAULT_MARKS if m in text]
    check("no fault on the console", not marks, " ".join(marks) + "\n" + text[-600:])
finally:
    qemu.kill()
    qemu.wait()
    os.remove(disk)
    if log:
        with open(log, "wb") as f:
            f.write(out)

print("FAILED" if failed else "all checks passed")
sys.exit(1 if failed else 0)
