#!/usr/bin/env python3
"""Test of the USB CDC Ethernet driver (drivers/usb/usb_cdc_ecm.c, docs/drivers/usb.md) in QEMU, with a USB Ethernet
adapter (usb-net) as the only network card, on the PC machine.

usage: tools/usb-ecm-test.py [build directory]      (default: build-amd64; build it first)

QEMU's usb-net offers two configurations: RNDIS first, CDC Ethernet second. The test checks that the second one is
chosen, the MAC address read from the adapter's string, the DHCP lease, a ping to the gateway, a file fetched by
the guest with wget from an HTTP server on this computer, SSH with a key and scp in both directions; then the
adapter is pulled (the interface goes away) and plugged in again (a new lease, SSH again).

Needs OpenSSH on this computer and two free ports on 127.0.0.1: USB_ECM_TEST_PORT (default 2290) for ssh and
USB_ECM_HTTP_PORT (default 8090) for the HTTP server. Only the standard library."""
import functools
import http.server
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time

root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
build = os.path.join(root, sys.argv[1] if len(sys.argv) > 1 else "build-amd64")
port = int(os.environ.get("USB_ECM_TEST_PORT", "2290"))
http_port = int(os.environ.get("USB_ECM_HTTP_PORT", "8090"))
MAC = "52:54:00:12:34:57"
megabytes = 2                       # usb-net is a full-speed device: about 1 MB/s at best
work = tempfile.mkdtemp(prefix="c3os-usb-ecm-test-")
disk, qmp_path, key, page = (os.path.join(work, n) for n in ("disk.img", "qmp", "key", "page.txt"))
with open(disk, "wb") as f:
    f.truncate(256 << 20)
subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", key], check=True)
PAGE = "fetched-over-usb-ecm-" + os.urandom(4).hex()
with open(page, "w") as f:
    f.write(PAGE + "\n")

# the HTTP server the guest fetches from (10.0.2.2 is this computer in QEMU's user network)
class Quiet(http.server.SimpleHTTPRequestHandler):
    def log_message(self, *args):
        pass


handler = functools.partial(Quiet, directory=work)
server = http.server.ThreadingHTTPServer(("127.0.0.1", http_port), handler)
threading.Thread(target=server.serve_forever, daemon=True).start()

USB_NET = ["usb-net", "bus=xhci.0", "netdev=u0", "id=ecm", "mac=" + MAC]
qemu = subprocess.Popen(
    ["qemu-system-x86_64", "-M", "q35", "-cpu", "max", "-m", "2G", "-kernel", os.path.join(build, "c3os.bin"),
     "-vga", "none", "-device", "ramfb", "-device", "virtio-keyboard-pci", "-device", "virtio-rng-pci",
     "-drive", f"file={disk},if=none,format=raw,id=hd0", "-device", "virtio-blk-pci,drive=hd0",
     "-device", "nec-usb-xhci,id=xhci",
     "-netdev", f"user,id=u0,hostfwd=tcp:127.0.0.1:{port}-:22", "-device", ",".join(USB_NET),
     "-qmp", f"unix:{qmp_path},server,nowait", "-display", "none", "-serial", "stdio", "-monitor", "none"],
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


def interface(seconds, start=0):
    """The name the adapter's interface got (numbers are system-wide: not always en0), or None."""
    end = time.time() + seconds
    while time.time() < end:
        m = re.search(rb"\] (en\d+): usb-ecm " + MAC.encode() + rb", link up", out[start:])
        if m:
            return m.group(1).decode()
        time.sleep(0.05)
    return None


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


def qmp(command, arguments):
    s = socket.socket(socket.AF_UNIX)
    s.connect(qmp_path)
    f = s.makefile("rw")
    f.readline()
    for c, a in (("qmp_capabilities", {}), (command, arguments)):
        f.write(json.dumps({"execute": c, "arguments": a}) + "\n")
        f.flush()
        while "return" not in (line := f.readline()):
            if "error" in line:
                sys.exit("usb-ecm-test: QMP: " + line)
    s.close()


def remote(program, *args):
    """Run ssh or scp against the guest with the test key."""
    opts = ["-i", key, "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null", "-o", "BatchMode=yes",
            "-o", "IdentitiesOnly=yes", "-o", "LogLevel=ERROR", "-o", "ConnectTimeout=15"]
    opts += ["-P", str(port), "-O"] if program == "scp" else ["-p", str(port)]
    return subprocess.run([program] + opts + list(args), stdin=subprocess.DEVNULL, capture_output=True, timeout=300)


failed = 0


def check(name, ok, detail=""):
    global failed
    print(("ok   " if ok else "FAIL ") + name
          + ("\n     " + detail.strip().replace("\n", "\n     ") if not ok and detail else ""), flush=True)
    failed += 0 if ok else 1


def tail():
    return out.decode(errors="replace")[-1500:]


try:
    check("boot", wait_for("login:", 90), tail())
    check("the adapter's address is read from its string", wait_for("Ethernet adapter " + MAC, 5), tail())
    name = interface(10)
    check("the interface comes up with it", name is not None, tail())
    check("DHCP lease", wait_for(f"{name}: address 10.0.2.15", 30), tail())
    run("root", 10)
    t = run("cat /proc/hardware")
    check("the CDC Ethernet configuration is chosen (/proc/hardware)", "usb_cdc_ecm" in t, t)
    t = run("ping -c 3 10.0.2.2", 30)
    check("ping the gateway", "time=" in t, t)
    print("".join("     " + line.strip() + "\n" for line in t.splitlines() if "time=" in line), end="")
    t = run(f"wget http://10.0.2.2:{http_port}/page.txt -O -", 30)
    check("wget from an HTTP server on this computer", PAGE in t, t)

    with open(key + ".pub") as f:
        public = " ".join(f.read().split()[:2])
    run("mkdir /home; mkdir /root; mkdir ~/.ssh; cd ~/.ssh")
    run(f"echo {public} > authorized_keys")
    run("cd /")
    t = run("service enable sshd; service start sshd; echo rc=$?")
    check("sshd is switched on", "rc=0" in t.split("echo rc=$?", 1)[-1], t)
    p = remote("ssh", "root@127.0.0.1", "echo over-usb-ecm")
    check("ssh with a key", p.stdout.strip() == b"over-usb-ecm", p.stderr.decode(errors="replace") + tail())
    up, down = os.path.join(work, "up"), os.path.join(work, "down")
    with open(up, "wb") as f:
        f.write(os.urandom(megabytes << 20))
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

    start = len(out)
    qmp("device_del", {"id": "ecm"})
    check("pulling the adapter removes the interface", wait_for(f"{name}: removed", 10, start), tail())
    start = len(out)
    qmp("device_add", {"driver": "usb-net", "bus": "xhci.0", "netdev": "u0", "id": "ecm", "mac": MAC})
    name = interface(15, start)
    check("plugged in again: a new interface and lease",
          name is not None and wait_for(f"{name}: address 10.0.2.15", 30, start), tail())
    p = remote("ssh", "root@127.0.0.1", "echo again")
    check("ssh works again", p.stdout.strip() == b"again", p.stderr.decode(errors="replace") + tail())
    print("".join("     " + line + "\n" for line in out.decode(errors="replace").splitlines()
                  if "[usb] port" in line or "[net] en" in line), end="")
finally:
    qemu.kill()
    qemu.wait()
    server.shutdown()
    shutil.rmtree(work, ignore_errors=True)
print(f"usb-ecm-test: {failed} failed")
sys.exit(1 if failed else 0)
