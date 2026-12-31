#!/usr/bin/env python3
"""Run dynamic x86-64 glibc programs on MeoOS amd64 in QEMU.

    tools/glibc-test.py BUILD TREE

BUILD is an amd64 build directory with c3os.bin. TREE holds the files at the paths the programs ask for: the
dynamic loader in lib64/, libc and the other libraries in lib/x86_64-linux-gnu/, programs of a distribution in
ladder/ (true, echo, hello, uname, cat, ls, sha256sum: of Debian's coreutils and hello packages), an
etc/ld.so.conf that holds the line "# read me", and what
tools/glibc/build.sh adds. None of that is in the repository: it is other people's binaries. Needs the SenFS host
tool (made here if it is missing). The disk image is made anew each time and removed afterwards."""
import hashlib
import os
import subprocess
import sys
import tempfile
import threading
import time
import hostsdk  # noqa: F401  (SDKROOT on macOS)

root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if len(sys.argv) != 3:
    sys.exit(__doc__)
build, TREE = sys.argv[1], os.path.abspath(sys.argv[2])
subprocess.run(["make", "-C", os.path.join(root, "senfs"), "tool", "BUILD=build"], check=True, stdout=subprocess.DEVNULL)
senfs = os.path.join(root, "senfs", "build", "senfs")

work = tempfile.mkdtemp(prefix="c3-glibc-")
disk = os.path.join(work, "disk.img")
# A formatted volume is not formatted again by the kernel; files are root's and not writable by others, which is
# what installed code under /lib and /lib64 has to be.
subprocess.run([senfs, "mkfs", disk, "--create", "256M"], check=True)
subprocess.run([senfs, "put", "-r", disk, TREE, "/", "--mode", "755"], check=True)

qemu = subprocess.Popen(
    ["qemu-system-x86_64", "-M", "q35", "-cpu", "max", "-smp", os.environ.get("QEMU_SMP", "4"), "-m", "2G", "-kernel", os.path.join(build, "c3os.bin"),
     "-vga", "none", "-device", "ramfb", "-device", "virtio-keyboard-pci", "-device", "virtio-tablet-pci",
     "-drive", f"file={disk},if=none,format=raw,id=hd0", "-device", "virtio-blk-pci,drive=hd0",
     "-device", "virtio-rng-pci", "-display", "none", "-serial", "stdio", "-monitor", "none", "-no-reboot"],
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
    while time.time() < end and qemu.poll() is None:
        if text.encode() in out[start:]:
            return True
        time.sleep(0.1)
    return text.encode() in out[start:]


def run(command, seconds=60):
    start = len(out)
    qemu.stdin.write((command + "; echo @@$?@@\r").encode())
    qemu.stdin.flush()
    wait_for("@@\r\nroot@", seconds, start + len(command) + 8)
    return out[start:].decode(errors="replace")


failed = 0


def check(name, ok, detail):
    global failed
    failed += not ok
    print(("ok   " if ok else "FAIL ") + name)
    if not ok:
        print("     " + detail.strip().replace("\n", "\n     "))


def digest(path):
    with open(os.path.join(TREE, path), "rb") as f:
        return hashlib.sha256(f.read()).hexdigest()


try:
    if not wait_for("login:", 120):
        sys.exit("no login prompt:\n" + out.decode(errors="replace")[-2000:])
    qemu.stdin.write(b"root\r")
    qemu.stdin.flush()
    wait_for("root@", 60)
    t = run("/ladder/true")
    check("the dynamic loader starts a program", "@@0@@" in t, t)
    t = run("/ladder/echo ok-$((40+2))")
    check("arguments and output", "ok-42\r" in t and "@@0@@" in t, t)
    t = run("/ladder/hello")
    check("GNU hello", "Hello, world!" in t and "@@0@@" in t, t)
    t = run("/ladder/uname -m")
    check("uname says x86_64", "x86_64" in t, t)
    # A program run by its path is sandboxed: it reads what every app may read, the system's libraries among it
    t = run("/ladder/cat /etc/ld.so.conf")
    check("reading a file", "# read me" in t and "@@0@@" in t, t)
    t = run("/ladder/ls -l /lib64")
    check("a folder with owners and times (stat, getdents)", "ld-linux-x86-64.so.2" in t and "@@0@@" in t, t)
    t = run("/ladder/sha256sum /lib/x86_64-linux-gnu/libc.so.6", 180)
    check("2 MB read and hashed, the same as here", digest("lib/x86_64-linux-gnu/libc.so.6") in t, t)
    # execve() by a system app, which may start a program by its path
    t = run("find /ladder -name uname -exec {} -m ';'")
    check("execve() of a dynamic program", "x86_64" in t and "@@0@@" in t, t)
    t = run("/ladder/threads", 180)
    check("threads with thread-local storage and floating point", "threads: ok, sum 160000" in t, t)
    t = run("/ladder/dl")
    check("dlopen() of a library with thread-local storage", "dl: ok" in t, t)
    t = run("/ladder/cxx", 180)
    check("C++ exceptions, also in threads", "cxx: ok" in t, t)
    t = run("/ladder/start", 180)
    check("auxiliary vector and a signal on an alternate stack", "start: ok" in t and "@@0@@" in t, t)
    missing = sorted({line.strip() for line in out.decode(errors="replace").splitlines() if "is not implemented" in line})
    if missing:
        print("calls that were asked for and are missing:\n     " + "\n     ".join(missing))
finally:
    qemu.kill()
    qemu.wait()
    with open(os.path.join(root, build, "glibc-test.log"), "wb") as f:
        f.write(out)
    os.unlink(disk)
    os.rmdir(work)

print(f"{failed} failed; console in {build}/glibc-test.log")
sys.exit(1 if failed else 0)
