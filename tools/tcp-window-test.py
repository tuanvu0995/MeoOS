#!/usr/bin/env python3
"""Test of TCP window scaling between two MeoOS machines (net/lwipopts.h, docs/network/network.md, "Buffers and memory").

usage: tools/tcp-window-test.py [build directory]   (default: build-arm64; build it first)

QEMU's user network does not offer window scaling, so no test that goes through it sees a window above 64 KB.
Here two ARM64 guests share a link: A serves a file with httpd, B fetches it with wget, and the frames are held
back (a round trip of about twice DELAY_MS). It checks that both ends offer scaling, that the file arrives unchanged
and that it arrives faster than a 64 KB window allows. The user network is only there to give the two their
addresses: its link is cut before the transfer, because it answers connections it has no part in with a reset.
Uses 127.0.0.1 port TCP_WINDOW_TEST_PORT (default 52312) for the link between the guests. Standard library only."""
import json
import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

DELAY_MS = 50
MEGABYTES = 32
root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
build = os.path.join(root, sys.argv[1] if len(sys.argv) > 1 else "build-arm64")
port = int(os.environ.get("TCP_WINDOW_TEST_PORT", "52312"))
work = tempfile.mkdtemp(prefix="c3os-tcp-window-test-")
guests = []
failed = 0


def check(name, ok, detail=""):
    global failed
    print(("ok   " if ok else "FAIL ") + name
          + ("\n     " + detail.strip().replace("\n", "\n     ") if not ok and detail else ""), flush=True)
    failed += 0 if ok else 1


class Guest:
    def __init__(self, name, nic):
        disk = os.path.join(work, name + ".img")
        with open(disk, "wb") as f:
            f.truncate(256 << 20)
        self.qmp_path = os.path.join(work, name + ".qmp")
        self.qemu = subprocess.Popen(
            ["qemu-system-aarch64", "-M", "virt,gic-version=2,highmem-ecam=off", "-cpu", "cortex-a57", "-smp", "2",
             "-m", "512M", "-kernel", os.path.join(build, "c3os.elf"), "-global", "virtio-mmio.force-legacy=false",
             "-device", "virtio-rng-device", "-drive", f"file={disk},if=none,format=raw,id=hd0",
             "-device", "virtio-blk-device,drive=hd0", "-qmp", f"unix:{self.qmp_path},server,nowait",
             "-display", "none", "-serial", "stdio", "-monitor", "none"] + nic,
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.out = bytearray()
        guests.append(self)
        threading.Thread(target=self.read, daemon=True).start()

    def read(self):
        while data := self.qemu.stdout.read1(4096):
            self.out.extend(data)

    def wait_for(self, text, seconds):
        end = time.time() + seconds
        while time.time() < end:
            if text.encode() in self.out:
                return
            time.sleep(0.05)
        sys.exit(f"tcp-window-test: no '{text}':\n" + self.out.decode(errors="replace")[-2000:])

    def run(self, cmd, seconds=30):
        """Type a command on the serial console and return what it printed up to the next prompt."""
        start = len(self.out)
        self.qemu.stdin.write((cmd + "\r").encode())
        self.qemu.stdin.flush()
        end = time.time() + seconds
        while time.time() < end:
            text = self.out[start:].decode(errors="replace")
            if "root@meoos" in text and text.rstrip().endswith("#"):
                break
            time.sleep(0.05)
        return self.out[start:].decode(errors="replace")

    def login(self):
        self.wait_for("login:", 90)
        self.run("root", 10)
        time.sleep(2)

    def cut(self, netdev):
        s = socket.socket(socket.AF_UNIX)
        s.connect(self.qmp_path)
        f = s.makefile("rw")
        f.readline()
        for command, arguments in (("qmp_capabilities", {}), ("set_link", {"name": netdev, "up": False})):
            f.write(json.dumps({"execute": command, "arguments": arguments}) + "\n")
            f.flush()
            while "return" not in (line := f.readline()):
                if "error" in line:
                    sys.exit("tcp-window-test: QMP: " + line)
        s.close()


def offered_scales(pcap):
    """The window scale option of every SYN and SYN-ACK in a capture (None: not offered)."""
    with open(pcap, "rb") as f:
        data = f.read()
    at, found = 24, {"SYN": set(), "SYN-ACK": set()}
    while at + 16 <= len(data):
        length = struct.unpack_from("<I", data, at + 8)[0]
        p = data[at + 16:at + 16 + length]
        at += 16 + length
        if len(p) < 54 or p[12:14] != b"\x08\x00" or p[23] != 6:
            continue
        tcp = 14 + (p[14] & 15) * 4
        if not p[tcp + 13] & 2:
            continue
        options, i, scale = p[tcp + 20:tcp + (p[tcp + 12] >> 4) * 4], 0, None
        while i < len(options) and options[i]:
            if options[i] == 1:
                i += 1
                continue
            if options[i] == 3:
                scale = options[i + 2]
            i += max(options[i + 1], 2)
        found["SYN-ACK" if p[tcp + 13] & 16 else "SYN"].add(scale)
    return found


try:
    server = Guest("a", ["-netdev", "user,id=user0", "-netdev", f"socket,id=link0,listen=127.0.0.1:{port}",
                         "-netdev", "hubport,id=hu,hubid=0,netdev=user0",
                         "-netdev", "hubport,id=hs,hubid=0,netdev=link0", "-netdev", "hubport,id=hn,hubid=0",
                         "-device", "e1000e,netdev=hn,romfile="])
    server.wait_for("en0: address 10.0.2.15", 90)
    server.login()
    server.run("mkdir /var; mkdir /var/www")
    made = server.run(f"head -c {MEGABYTES << 20} /dev/random > /var/www/big; ls -l /var/www", 120)
    check(f"the server has a file of {MEGABYTES} MB", str(MEGABYTES << 20) in made.split("ls -l /var/www", 1)[-1], made)
    server.run("service enable httpd; service start httpd")
    want = server.run("sha256sum /var/www/big", 60)

    pcap = os.path.join(work, "link.pcap")
    client = Guest("b", ["-netdev", f"socket,id=n0,connect=127.0.0.1:{port}",
                         "-device", "e1000e,netdev=n0,romfile=,mac=52:54:00:00:00:02",
                         "-object", f"filter-buffer,id=delay,netdev=n0,interval={DELAY_MS * 1000}",
                         "-object", f"filter-dump,id=dump,netdev=n0,file={pcap},maxlen=128"])
    client.wait_for("en0: address 10.0.2.", 90)
    client.login()
    server.cut("user0")

    started = time.time()
    said = client.run("wget http://10.0.2.15/big -O /tmp/big", 200)
    rate = MEGABYTES / (time.time() - started)
    got = client.run("sha256sum /tmp/big", 60)
    digest = [word for word in want.split() if len(word) == 64]
    check("the file arrives whole and unchanged",
          f"[{MEGABYTES << 20} bytes]" in said and bool(digest) and digest[0] in got, said + got)
    scales = offered_scales(pcap)
    check("both ends offer window scaling", all(s and None not in s for s in scales.values()), str(scales))
    # data and acknowledgements are each held until the next release: the round trip is about twice the delay
    limit = 65535 / (2 * DELAY_MS / 1000) / (1 << 20)
    check(f"faster than a 64 KB window allows ({limit:.1f} MB/s at {2 * DELAY_MS} ms)", rate > 2 * limit,
          f"{rate:.1f} MB/s")
    print(f"     {MEGABYTES} MB at {rate:.1f} MB/s")
finally:
    for guest in guests:
        guest.qemu.kill()
        guest.qemu.wait()
    shutil.rmtree(work, ignore_errors=True)
print(f"tcp-window-test: {failed} failed")
sys.exit(1 if failed else 0)
