#!/usr/bin/env python3
"""Test of the e1000e driver (drivers/e1000e.c, docs/drivers/e1000e.md) in QEMU, with that card as the only one.

usage: tools/e1000e-test.py [--amd64] [--delay MS] [--samples N] [build directory]
(default: build-arm64 or build-amd64; build it first)

Boots a fresh disk with the cable unplugged, plugs it in, and checks the driver's log, the DHCP lease, SSH with
a key and scp in both directions, unplugs and plugs the cable again, and restarts with the cable in. The I219
code (drivers/e1000e_pch.c) does not run here.

--delay MS holds the frames in both directions back in QEMU (a filter-buffer released every MS ms), for a round
trip of up to about twice that long. Without it the round trip is near zero, and a transfer rate that is bounded by a window
divided by the round trip does not show. The rates are printed, not judged. Needs OpenSSH on this computer and a
free port on 127.0.0.1: E1000E_TEST_PORT (default 52210). Without --delay a transfer slower than SCP_MIN_MBS
(default 1) MB/s fails. Only the standard library.

It also prints how long a new connection waits for the SSH banner after a short and after a long quiet spell (N
of each, default 3), which is the delay a driver that polls adds. A kernel built with
TEST_DEFS=-DE1000E_POLL_LOG logs how often the driver's task runs, and the figure at rest is printed; with
-DE1000E_NO_IRQ as well the driver takes no interrupt, the case of a PC whose interrupt line never fires. On amd64
the card must use MSI, and messages must arrive during the transfers."""
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time

root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
args = [a for a in sys.argv[1:] if a != "--amd64"]
amd64 = "--amd64" in sys.argv
delay_ms = 0
if "--delay" in args:
    at = args.index("--delay")
    delay_ms = int(args[at + 1])
    del args[at:at + 2]
samples = 3
if "--samples" in args:
    at = args.index("--samples")
    samples = int(args[at + 1])
    del args[at:at + 2]
megabytes = 16 if delay_ms else 8
build = os.path.join(root, args[0] if args else "build-amd64" if amd64 else "build-arm64")
port = int(os.environ.get("E1000E_TEST_PORT", "52210"))
work = tempfile.mkdtemp(prefix="c3os-e1000e-test-")
disk, qmp_path, key = (os.path.join(work, n) for n in ("disk.img", "qmp", "key"))
with open(disk, "wb") as f:
    f.truncate(256 << 20)
subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", key], check=True)

if amd64:
    machine = ["qemu-system-x86_64", "-M", "q35", "-cpu", "max", "-m", "2G", "-kernel", os.path.join(build, "c3os.bin"),
               "-vga", "none", "-device", "ramfb", "-device", "virtio-keyboard-pci", "-device", "virtio-rng-pci",
               "-drive", f"file={disk},if=none,format=raw,id=hd0", "-device", "virtio-blk-pci,drive=hd0"]
else:
    # highmem-ecam=off: the kernel reaches PCI configuration space only in the first gigabyte
    machine = ["qemu-system-aarch64", "-M", "virt,gic-version=2,highmem-ecam=off", "-cpu", "cortex-a57", "-smp", "2",
               "-m", "512M", "-kernel", os.path.join(build, "c3os.elf"), "-global", "virtio-mmio.force-legacy=false",
               "-device", "ramfb", "-device", "virtio-keyboard-device", "-device", "virtio-rng-device",
               "-drive", f"file={disk},if=none,format=raw,id=hd0", "-device", "virtio-blk-device,drive=hd0"]
qemu = subprocess.Popen(
    machine + [
     "-netdev", f"user,id=n0,hostfwd=tcp:127.0.0.1:{port}-:22",
     "-device", "e1000e,netdev=n0,id=nic0,romfile=",
     *(["-object", f"filter-buffer,id=delay,netdev=n0,interval={delay_ms * 1000}"] if delay_ms else []),
     "-S", "-qmp", f"unix:{qmp_path},server,nowait", "-display", "none", "-serial", "stdio", "-monitor", "none"],
    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
out = bytearray()


def reader():
    while data := qemu.stdout.read1(4096):
        out.extend(data)


threading.Thread(target=reader, daemon=True).start()


def wait_for(text, seconds, start=0):
    end = time.time() + seconds
    while time.time() < end:
        if text.encode() in out[start:]:
            return True
        time.sleep(0.05)
    return False


def run(cmd, seconds=20):
    """Type a command on the serial console and return what it printed up to the next prompt."""
    start = len(out)
    qemu.stdin.write((cmd + "\r").encode())
    qemu.stdin.flush()
    end = time.time() + seconds
    while time.time() < end:
        text = out[start:].decode(errors="replace")
        if "root@meoos" in text and text.rstrip().endswith("#"):
            break
        time.sleep(0.05)
    return out[start:].decode(errors="replace")


def qmp(*commands):
    for _ in range(100):
        if os.path.exists(qmp_path):
            break
        time.sleep(0.05)
    s = socket.socket(socket.AF_UNIX)
    s.connect(qmp_path)
    f = s.makefile("rw")
    f.readline()
    for command, arguments in [("qmp_capabilities", {})] + list(commands):
        f.write(json.dumps({"execute": command, "arguments": arguments}) + "\n")
        f.flush()
        while "return" not in (line := f.readline()):
            if "error" in line:
                sys.exit("e1000e-test: QMP: " + line)
    s.close()


def cable(up):
    return ("set_link", {"name": "nic0", "up": up})


def remote(program, *args):
    """Run ssh or scp against the guest with the test key."""
    opts = ["-i", key, "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null", "-o", "BatchMode=yes",
            "-o", "IdentitiesOnly=yes", "-o", "LogLevel=ERROR", "-o", "ConnectTimeout=15"]
    opts += ["-P", str(port), "-O"] if program == "scp" else ["-p", str(port)]
    return subprocess.run([program] + opts + list(args), stdin=subprocess.DEVNULL, capture_output=True, timeout=300)


def msi_count():
    """The messages that have arrived on all msi-N lines together: the card is the only device with one here."""
    lines = (line.split() for line in run("cat /proc/interrupts").splitlines())
    return sum(int(n) for f in lines if f and f[-1].startswith("msi-") for n in f[1:-1])


def banner_ms(quiet):
    """Leave the guest alone for 'quiet' seconds, then time a new connection up to the SSH banner."""
    times = []
    for i in range(samples):
        time.sleep(quiet + 0.0137 * (i % 7))           # not in step with a periodic poll
        started = time.perf_counter()
        with socket.create_connection(("127.0.0.1", port), timeout=15) as s:
            banner = s.recv(4)
        times.append((time.perf_counter() - started) * 1000 if banner == b"SSH-" else float("inf"))
    return sum(times) / len(times), max(times)


failed = 0
MSI_MIN = 100               # far more come with 16 MB of files; a card that has stopped sending gives none


def check(name, ok, detail=""):
    global failed
    print(("ok   " if ok else "FAIL ") + name
          + ("\n     " + detail.strip().replace("\n", "\n     ") if not ok and detail else ""), flush=True)
    failed += 0 if ok else 1


def tail():
    return out.decode(errors="replace")[-1500:]


try:
    qmp(cable(False), ("cont", {}))                         # no cable while the driver starts
    check("boot", wait_for("login:", 60), tail())
    check("the card is found by its PCI id", wait_for("82574L (8086:10d3)", 5), tail())
    check("MAC address and interface", wait_for("en0: e1000e 52:54:00:12:34:56, link down", 5), tail())
    run("root", 10)
    time.sleep(2)
    t = run("ifconfig")
    check("no address without a cable", "10.0.2.15" not in t, t)
    check("the hardware's state is in the log", wait_for("[e1000e] set up: CTRL ", 1), tail())
    check("counters are reported while there is no address", wait_for("[e1000e] wire: sent ", 10), tail())

    start = len(out)
    qmp(cable(True))
    check("link up is logged with its speed", wait_for("[e1000e] link up, 1000 Mb/s full duplex", 10, start), tail())
    check("DHCP lease after the cable is plugged in", wait_for("en0: address 10.0.2.15", 20, start), tail())
    for message in ("sent DHCP DISCOVER", "received DHCP OFFER", "sent DHCP REQUEST", "received DHCP ACK"):
        check("the log shows: " + message, wait_for("[e1000e] " + message, 1, start), tail())

    with open(key + ".pub") as f:
        public = " ".join(f.read().split()[:2])
    run("mkdir /home; mkdir /root; mkdir ~/.ssh; cd ~/.ssh")
    run(f"echo {public} > authorized_keys")
    run("cd /")
    t = run("service enable sshd; service start sshd; echo rc=$?")
    check("sshd is switched on", "rc=0" in t.split("echo rc=$?", 1)[-1], t)

    p = remote("ssh", "root@127.0.0.1", "echo over-e1000e")
    check("ssh with a key", p.stdout.strip() == b"over-e1000e", p.stderr.decode(errors="replace") + tail())
    for quiet, name in ((0.5, "short"), (8, "long")):
        mean, worst = banner_ms(quiet)
        check(f"a connection after a {name} quiet spell is answered", worst < 1000, f"{worst:.0f} ms")
        print(f"     SSH banner after {quiet} s quiet: mean {mean:.1f} ms, worst {worst:.1f} ms ({samples} samples)")
    if b"polls per second" in out:
        start = len(out)
        time.sleep(31)                                  # the second report from here covers rest only
        rates = out[start:].decode(errors="replace").split("polls per second: ")[1:]
        print("     polls per second at rest: " + ", ".join(r.split()[0] for r in rates))
    t = run("ping -c 5 10.0.2.2", 30)
    times = [float(word[5:]) for word in t.split() if word.startswith("time=")]
    if times:
        print(f"     round trip {sum(times) / len(times):.1f} ms (ping from the guest)")
    up, down = os.path.join(work, "up"), os.path.join(work, "down")
    with open(up, "wb") as f:
        f.write(os.urandom(megabytes << 20))
    msi = amd64 and "[e1000e] MSI interrupt" in out.decode(errors="replace")
    if amd64 and b"[e1000e] no interrupt" not in out:
        check("the card interrupts by MSI", msi, tail())
    before = msi_count() if msi else 0
    started = time.time()
    p = remote("scp", up, "root@127.0.0.1:/tmp/blob")
    up_s = time.time() - started
    check(f"scp upload of {megabytes} MB", p.returncode == 0, p.stderr.decode(errors="replace") + tail())
    started = time.time()
    p = remote("scp", "root@127.0.0.1:/tmp/blob", down)
    down_s = time.time() - started
    with open(up, "rb") as a:
        same = os.path.exists(down) and open(down, "rb").read() == a.read()
    check("scp download returns the same bytes", p.returncode == 0 and same, p.stderr.decode(errors="replace"))
    print(f"     upload {megabytes / up_s:.2f} MB/s, download {megabytes / down_s:.2f} MB/s")
    if msi:
        arrived = msi_count() - before
        check("messages arrive while the files move (/proc/interrupts)", arrived >= MSI_MIN, f"{arrived} arrived\n" + tail())
        print(f"     {arrived} messages during the two transfers")
    polled = out.count(b"frames arrived without an interrupt: polling")
    print(f"     \"frames arrived without an interrupt: polling\" in the log: {'yes' if polled else 'no'}")
    if not delay_ms:                                        # frames left to a slow poll: well under this
        floor = float(os.environ.get("SCP_MIN_MBS", "1"))
        check(f"frames are received without waiting: both ways above {floor:g} MB/s",
              min(megabytes / up_s, megabytes / down_s) >= floor, tail())

    p = remote("ssh", "-o", "RekeyLimit=256K", "root@127.0.0.1", "cat /tmp/blob")
    with open(up, "rb") as a:
        check("new keys every 256 KB while a file is read", p.returncode == 0 and p.stdout == a.read(),
              p.stderr.decode(errors="replace"))

    start = len(out)
    qmp(cable(False))
    check("cable out is noticed", wait_for("[e1000e] link down", 10, start), tail())
    time.sleep(1)
    t = run("ifconfig")
    check("the lease is dropped", "10.0.2.15" not in t, t)
    start = len(out)
    qmp(cable(True))
    check("a new lease after plugging in again", wait_for("en0: address 10.0.2.15", 20, start), tail())
    p = remote("ssh", "root@127.0.0.1", "echo again")
    check("ssh works again", p.stdout.strip() == b"again", p.stderr.decode(errors="replace"))
    start = len(out)
    qmp(("system_reset", {}))                               # the cable stays in: the link is up at start
    check("a lease when the cable is in from the start", wait_for("en0: address 10.0.2.15", 60, start), tail())
    print("".join(line + "\n" for line in out.decode(errors="replace").splitlines() if "[e1000e]" in line), end="")
finally:
    qemu.kill()
    qemu.wait()
    shutil.rmtree(work, ignore_errors=True)
print(f"e1000e-test: {failed} failed")
sys.exit(1 if failed else 0)
