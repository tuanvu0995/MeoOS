#!/usr/bin/env python3
"""Test of how a DHCP address is taken into use and checked for a conflict (docs/drivers/netif.md, "Address conflicts").

usage: tools/dhcp-test.py [build directory]     (default: build-arm64; build it first)

Boots a fresh disk in QEMU with a virtio network card whose other end is this script: a DHCP server and a
neighbour that answers ARP. Checks that the address answers right after the acknowledgement while the ARP
probes are still going out, and that an address which somebody else holds is declined and replaced. It also checks
what the stack's timers carry: that a conflict long after the last one is answered and a second one at once gives
the address up, that a lost DISCOVER and a lost REQUEST are sent again, and that a short lease is renewed (which
takes one to two minutes). Needs a free port on 127.0.0.1 (DHCP_TEST_PORT, default 52230). Only the standard library."""
import os
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
build = os.path.join(root, sys.argv[1] if len(sys.argv) > 1 else "build-arm64")
port = int(os.environ.get("DHCP_TEST_PORT", "52230"))
work = tempfile.mkdtemp(prefix="c3os-dhcp-test-")
disk = os.path.join(work, "disk.img")
with open(disk, "wb") as f:
    f.truncate(256 << 20)

SERVER_IP, SERVER_MAC = bytes([10, 9, 0, 1]), bytes.fromhex("020000000001")
OTHER_MAC = bytes.fromhex("020000000099")
BROADCAST = b"\xff" * 6
FIRST, SECOND = bytes([10, 9, 0, 2]), bytes([10, 9, 0, 3])
DISCOVER, OFFER, REQUEST, DECLINE, ACK = 1, 2, 3, 4, 5
lease_seconds = 3600

listener = socket.socket()
listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
listener.bind(("127.0.0.1", port))
listener.listen(1)
listener.settimeout(30)
qemu = subprocess.Popen(
    ["qemu-system-aarch64", "-M", "virt,gic-version=2", "-cpu", "cortex-a57", "-smp", "2", "-m", "512M",
     "-kernel", os.path.join(build, "c3os.elf"), "-global", "virtio-mmio.force-legacy=false",
     "-device", "ramfb", "-device", "virtio-keyboard-device", "-device", "virtio-rng-device",
     "-drive", f"file={disk},if=none,format=raw,id=hd0", "-device", "virtio-blk-device,drive=hd0",
     "-netdev", f"socket,id=n0,connect=127.0.0.1:{port}", "-device", "virtio-net-device,netdev=n0",
     "-display", "none", "-serial", "stdio", "-monitor", "none"],
    stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
out = bytearray()
threading.Thread(target=lambda: [out.extend(d) for d in iter(lambda: qemu.stdout.read1(4096), b"")],
                 daemon=True).start()
failed = 0


def check(name, ok, detail=""):
    global failed
    print(("ok   " if ok else "FAIL ") + name + ("\n     " + detail if not ok and detail else ""), flush=True)
    failed += 0 if ok else 1


def send(frame):
    frame = frame.ljust(60, b"\0")
    wire.sendall(struct.pack(">I", len(frame)) + frame)


def recv_exact(n):
    data = b""
    while len(data) < n:
        part = wire.recv(n - len(data))
        if not part:
            raise ConnectionError("QEMU closed the network")
        data += part
    return data


def recv(seconds):
    """The next frame from the guest, or None."""
    wire.settimeout(seconds)
    try:
        head = wire.recv(4, socket.MSG_PEEK)
    except TimeoutError:
        return None
    if not head:
        raise ConnectionError("QEMU closed the network")
    wire.settimeout(10)
    return recv_exact(struct.unpack(">I", recv_exact(4))[0])


def arp(op, to, sender_mac, sender_ip, target_mac, target_ip):
    send(to + sender_mac + b"\x08\x06" + struct.pack(">HHBBH", 1, 0x800, 6, 4, op)
         + sender_mac + sender_ip + target_mac + target_ip)


def dhcp_of(frame):
    """(message type, request) if the frame is a DHCP message of the guest."""
    if frame[12:14] != b"\x08\x00" or frame[23] != 17:
        return None
    udp = frame[14 + (frame[14] & 15) * 4:]
    if udp[2:4] != struct.pack(">H", 67):
        return None
    message, at = udp[8:], 240
    while at + 1 < len(message) and message[at] != 255:
        if message[at] == 53:
            return message[at + 2], message
        at += 2 + message[at + 1] if message[at] else 1
    return None


def reply(kind, request, address):
    message = bytearray(240)
    message[0:4] = b"\x02\x01\x06\x00"
    message[4:8] = request[4:8]                             # transaction id
    message[16:20], message[20:24] = address, SERVER_IP
    message[28:44] = request[28:44]                         # client hardware address
    message[236:240] = b"\x63\x82\x53\x63"
    message += (bytes([53, 1, kind, 54, 4]) + SERVER_IP + bytes([51, 4]) + struct.pack(">I", lease_seconds)
                + bytes([1, 4, 255, 255, 255, 0, 3, 4]) + SERVER_IP + b"\xff")
    udp = struct.pack(">HHHH", 67, 68, 8 + len(message), 0) + message
    ip = bytearray(struct.pack(">BBHHHBBH", 0x45, 0, 20 + len(udp), 0, 0, 64, 17, 0) + SERVER_IP + b"\xff" * 4)
    total = sum(struct.unpack(">10H", ip))
    total = (total & 0xFFFF) + (total >> 16)
    ip[10:12] = struct.pack(">H", ~(total + (total >> 16)) & 0xFFFF)
    send(BROADCAST + SERVER_MAC + b"\x08\x00" + bytes(ip) + udp)


def serve(address, seconds, taken=False, ask=False, lose=False, renew=False):
    """Play the network for a while. Returns what was seen, with the times counted from the acknowledgement.
    taken: answer the guest's probes for the address as its holder. ask: ask for the address until answered.
    lose: let the first DISCOVER and the first REQUEST go unanswered. renew: end at the first renewal."""
    seen = {"ack": None, "usable": None, "probes": 0, "announcements": 0, "declined": None, "discovers": [],
            "requests": 0, "renewed": None}
    end, next_ask, begin = time.time() + seconds, 0.0, time.time()
    while time.time() < end:
        now = time.time()
        if ask and seen["ack"] and seen["usable"] is None and now >= next_ask:
            arp(1, BROADCAST, SERVER_MAC, SERVER_IP, b"\0" * 6, address)
            next_ask = now + 0.1
        frame = recv(0.05)
        if frame is None:
            continue
        message = dhcp_of(frame)
        since = time.time() - (seen["ack"] or begin)
        if message:
            kind, request = message
            if kind == DISCOVER:
                seen["discovers"].append(time.time() - begin)
                if not (lose and len(seen["discovers"]) == 1):
                    reply(OFFER, request, address)
            elif kind == REQUEST:
                seen["requests"] += 1
                if lose and seen["requests"] == 1:
                    continue
                reply(ACK, request, address)
                if renew and request[12:16] == address:     # the client names the address it has
                    seen["renewed"] = since
                    return seen
                seen["ack"] = seen["ack"] or time.time()
            elif kind == DECLINE:
                seen["declined"] = since
                return seen
        elif frame[12:14] == b"\x08\x06":
            op, = struct.unpack(">H", frame[20:22])
            mac, sender, target = frame[22:28], frame[28:32], frame[38:42]
            if op == 1 and sender == b"\0" * 4 and target == address:
                seen["probes"] += 1
                if taken:
                    arp(2, mac, OTHER_MAC, address, mac, b"\0" * 4)
            elif op == 1 and sender == target == address:
                seen["announcements"] += 1
            elif op == 1 and target == SERVER_IP:
                arp(2, mac, SERVER_MAC, SERVER_IP, mac, sender)
            elif op == 2 and sender == address and seen["usable"] is None:
                seen["usable"] = since
    return seen


def restart():
    """A new lease after a restart of the machine's network would need the link to drop: restart the guest."""
    global qemu, wire
    qemu.terminate()
    qemu.wait()
    wire.close()
    out.clear()
    qemu = subprocess.Popen(qemu.args, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    threading.Thread(target=lambda: [out.extend(d) for d in iter(lambda: qemu.stdout.read1(4096), b"")],
                     daemon=True).start()
    wire, _ = listener.accept()


def conflict(address):
    """Claim the guest's address as another host; whether it announced it again and whether it declined it."""
    arp(2, BROADCAST, OTHER_MAC, address, BROADCAST, address)
    seen = serve(address, 2)
    return seen["announcements"] > 0, seen["declined"] is not None


try:
    wire, _ = listener.accept()

    seen = serve(FIRST, 25, ask=True)
    check("the lease is acknowledged", seen["ack"] is not None)
    check("the address answers within 1 s of the acknowledgement",
          seen["usable"] is not None and seen["usable"] < 1, f"after {seen['usable']} s")
    check("the check still runs: three probes and the announcements",
          seen["probes"] == 3 and seen["announcements"] >= 2,
          f"{seen['probes']} probes, {seen['announcements']} announcements")

    time.sleep(1)
    serve(FIRST, 1)                                         # take what is queued
    defended, declined = conflict(FIRST)
    check("a conflict is answered with an announcement", defended and not declined)
    serve(FIRST, 12)                                        # longer than the 10 s of the defence
    defended, declined = conflict(FIRST)
    check("another one after 12 s is answered too", defended and not declined)
    defended, declined = conflict(FIRST)
    check("a second one at once gives the address up", declined)

    restart()
    seen = serve(FIRST, 25, taken=True)
    check("an address that somebody else holds is declined", seen["declined"] is not None,
          out.decode(errors="replace")[-800:])
    arp(1, BROADCAST, SERVER_MAC, SERVER_IP, b"\0" * 6, FIRST)
    until = time.time() + 2
    answered = False
    while time.time() < until:
        frame = recv(0.1)
        answered |= bool(frame) and frame[12:14] == b"\x08\x06" and frame[28:32] == FIRST and frame[20:22] == b"\0\2"
    check("... and no longer answers for it", not answered)
    seen = serve(SECOND, 25, ask=True)
    check("another address is asked for and used", seen["usable"] is not None,
          f"{len(seen['discovers'])} discovers, ack {seen['ack']}")

    restart()
    lease_seconds = 120
    seen = serve(FIRST, 30, ask=True, lose=True)
    check("a lost DISCOVER and a lost REQUEST are sent again",
          len(seen["discovers"]) >= 2 and seen["requests"] >= 2 and seen["usable"] is not None,
          f"{len(seen['discovers'])} discovers, {seen['requests']} requests")
    seen = serve(FIRST, 150, renew=True)
    check("a lease of 120 s is renewed", seen["renewed"] is not None, out.decode(errors="replace")[-800:])
finally:
    qemu.terminate()
    qemu.wait()
    for name in os.listdir(work):
        os.unlink(os.path.join(work, name))
    os.rmdir(work)
print("FAILED" if failed else "all DHCP tests passed")
sys.exit(1 if failed else 0)
