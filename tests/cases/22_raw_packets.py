"""Hostile Ethernet frames (replaces the raw packet checks of the removed security scripts).

QEMU sends every frame of the guest as a UDP datagram to this test and back (-netdev dgram), so the test is
the whole network: it answers ARP and DHCP as the router 10.0.2.2, and then sends what no sane peer would.
After each group of frames the guest must still answer a ping and a connection attempt, show no fault, and
give back the memory. Nothing leaves this computer.
"""
import random
import socket
import struct
import threading
import time
from c3test import *
from c3test.vm import load_arch

BOOT = False
ME_MAC, ME_IP = bytes.fromhex('525400aabb02'), bytes((10, 0, 2, 2))
GUEST_IP = bytes((10, 0, 2, 15))
BROADCAST = b'\xff' * 6
ECHO_PORT = 9999                    # UDP datagrams to it come back


def _sum(data):
    if len(data) % 2:
        data += b'\0'
    s = sum(struct.unpack('!%dH' % (len(data) // 2), data))
    while s >> 16:
        s = (s & 0xffff) + (s >> 16)
    return (~s) & 0xffff


def _eth(dst, kind, payload, src=ME_MAC):
    return dst + src + struct.pack('!H', kind) + payload


def _ip(proto, payload, src=ME_IP, dst=GUEST_IP, ident=1, frag=0, total=None, ihl=5, version=4, ttl=64):
    head = struct.pack('!BBHHHBBH4s4s', (version << 4) | ihl, 0, 20 + len(payload) if total is None else total,
                       ident, frag, ttl, proto, 0, src, dst)
    return head[:10] + struct.pack('!H', _sum(head)) + head[12:] + payload


def _udp(sport, dport, payload, length=None):
    return struct.pack('!HHHH', sport, dport, 8 + len(payload) if length is None else length, 0) + payload


def _tcp(sport, dport, flags, src=ME_IP, dst=GUEST_IP, seq=1000, options=b'', offset=None, ack=0):
    words = 5 + (len(options) + 3) // 4
    options = options + b'\0' * ((words - 5) * 4 - len(options))
    head = struct.pack('!HHIIBBHHH', sport, dport, seq, ack, (words if offset is None else offset) << 4, flags, 4096, 0, 0) + options
    check_sum = _sum(src + dst + struct.pack('!BBH', 0, 6, len(head)) + head)
    return head[:16] + struct.pack('!H', check_sum) + head[18:]


def _ping(ident, payload=b'c3os-ping'):
    body = struct.pack('!BBHHH', 8, 0, 0, ident, 1) + payload
    return body[:2] + struct.pack('!H', _sum(body)) + body[4:]


class Peer:
    """The other end of the guest's cable."""

    def __init__(self):
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(('127.0.0.1', 0))
        self.sock.settimeout(0.5)
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            s.bind(('127.0.0.1', 0))
            self.qemu_port = s.getsockname()[1]
        self.guest_mac = None
        self.pings = set()              # identifiers of echo replies seen
        self.synacks = set()            # our ports that got a SYN+ACK
        self.seqs = {}                  # ... and the guest's sequence number in it
        self.resets = set()             # our ports that got a RST
        self.stop = False
        threading.Thread(target=self._read, daemon=True).start()

    def qemu_args(self):
        return ['-netdev', 'dgram,id=n0,local.type=inet,local.host=127.0.0.1,local.port=%d,remote.type=inet,'
                'remote.host=127.0.0.1,remote.port=%d' % (self.qemu_port, self.sock.getsockname()[1]),
                '-device', load_arch().NIC + ',netdev=n0']

    def send(self, frame):
        self.sock.sendto(frame, ('127.0.0.1', self.qemu_port))

    def ip(self, proto, payload, **kw):
        self.send(_eth(self.guest_mac, 0x0800, _ip(proto, payload, **kw)))

    def _read(self):
        while not self.stop:
            try:
                f = self.sock.recv(65535)
            except socket.timeout:
                continue
            except OSError:
                return
            if len(f) < 34:
                if len(f) < 14:
                    continue
            src, kind = f[6:12], struct.unpack('!H', f[12:14])[0]
            if kind == 0x0806 and len(f) >= 42:
                if f[20:22] == b'\0\1' and f[38:42] == ME_IP:       # who has the router
                    self.send(_eth(src, 0x0806, struct.pack('!HHBBH', 1, 0x0800, 6, 4, 2) + ME_MAC + ME_IP + f[22:32]))
            elif kind == 0x0800 and len(f) >= 34:
                head = (f[14] & 15) * 4
                proto, data = f[23], f[14 + head:]
                if proto == 17 and len(data) > 250 and data[2:4] == struct.pack('!H', 67):
                    self._dhcp(src, data[8:])
                elif proto == 17 and len(data) >= 8 and data[2:4] == struct.pack('!H', ECHO_PORT):
                    port = struct.unpack('!H', data[0:2])[0]        # send it back from where it was sent to
                    self.send(_eth(src, 0x0800, _ip(17, _udp(ECHO_PORT, port, data[8:struct.unpack('!H', data[4:6])[0]]))))
                elif proto == 1 and len(data) >= 8 and data[0] == 0:
                    self.pings.add(struct.unpack('!H', data[4:6])[0])
                elif proto == 6 and len(data) >= 14:
                    port = struct.unpack('!H', data[2:4])[0]
                    if data[13] & 0x12 == 0x12:
                        self.seqs[port] = struct.unpack('!I', data[4:8])[0]
                        self.synacks.add(port)
                    if data[13] & 0x04:
                        self.resets.add(port)

    def _dhcp(self, mac, req):
        kind, options = 0, req[240:]
        i = 0
        while i + 1 < len(options) and options[i] != 255:
            if options[i] == 53:
                kind = options[i + 2]
            i += 2 + options[i + 1] if options[i] else 1
        if kind not in (1, 3):
            return
        self.guest_mac = mac
        reply = (struct.pack('!BBBBIHH', 2, 1, 6, 0, struct.unpack('!I', req[4:8])[0], 0, 0x8000) + bytes(4) + GUEST_IP + ME_IP +
                 bytes(4) + req[28:44] + bytes(192) + bytes((99, 130, 83, 99)))
        opts = bytes((53, 1, 2 if kind == 1 else 5)) + bytes((54, 4)) + ME_IP + bytes((51, 4, 0, 1, 0x51, 0x80))
        opts += bytes((1, 4, 255, 255, 255, 0)) + bytes((3, 4)) + ME_IP + b'\xff'
        packet = _ip(17, _udp(67, 68, reply + opts), dst=b'\xff' * 4)
        self.send(_eth(BROADCAST, 0x0800, packet))


def _alive(vm, what):
    """The guest answers a ping and a connection to its web server."""
    ident = random.randrange(1, 60000)

    def pinged():
        vm.peer.ip(1, _ping(ident))
        time.sleep(0.2)
        return ident in vm.peer.pings
    start = time.time()
    wait_for(pinged, 60, what="an answer to a ping " + what)
    vm.note("ping answered %.0f s %s" % (time.time() - start, what))
    port = random.randrange(20000, 60000)

    def connected():
        vm.peer.ip(6, _tcp(port, 80, 0x02))
        time.sleep(0.3)
        return port in vm.peer.synacks
    wait_for(connected, 15, what="the web server to accept a connection " + what)
    vm.peer.ip(6, _tcp(port, 80, 0x04, seq=1001))           # reset it again
    check_eq(vm.sh('true')[0], 0, "the console " + what)


def _after(vm, mark, what):
    _alive(vm, what)
    log = vm.since(mark)
    check('EXCEPTION' not in log and 'panic' not in log.lower(), "a fault after %s:\n%s" % (what, log[-800:]))


def _used(vm):
    """Memory in use in kB, without SenFS's cache: that grows 64 kB at a time and is kept on purpose."""
    time.sleep(8)                               # half open connections and waiting fragments time out slowly
    info = vm.meminfo()
    return info['MemUsed'] - info['FsCache']


def test_the_guest_takes_our_address(vm):
    vm.peer = Peer()
    vm.extra_args = vm.peer.qemu_args()
    vm.boot(fresh_disk=True, timeout=90)
    wait_for(lambda: vm.peer.guest_mac is not None, 40, what="a DHCP request from the guest")
    wait_for(lambda: '10.0.2.15' in vm.out('ifconfig'), 30, step=1, what="the address from our DHCP answer")
    vm.out('service enable httpd; service start httpd')
    _alive(vm, "after start-up")


test_the_guest_takes_our_address.timeout = 150


def test_broken_headers(vm):
    mark = vm.mark()
    p, mac = vm.peer, vm.peer.guest_mac
    good = _ip(1, _ping(1))
    for n in range(0, len(good) + 1):                       # every truncation
        p.send(_eth(mac, 0x0800, good[:n]))
    for bad in (_ip(1, _ping(2), ihl=0), _ip(1, _ping(2), ihl=4), _ip(1, _ping(2), ihl=15), _ip(1, _ping(2), total=0),
                _ip(1, _ping(2), total=19), _ip(1, _ping(2), total=65535), _ip(1, _ping(2), version=6),
                _ip(1, _ping(2), ttl=0), _ip(99, b'x' * 40), _ip(17, _udp(1, 53, b'x', length=0)),
                _ip(17, _udp(1, 53, b'x', length=65535)), _ip(17, b'\0\1\0'), _ip(6, b'\0\1\0\2'),
                _ip(6, _tcp(5, 80, 0x02, offset=0)), _ip(6, _tcp(5, 80, 0x02, offset=15)),
                _ip(6, _tcp(5, 80, 0x02, options=b'\x02\x00' * 8)), _ip(6, _tcp(5, 80, 0x02, options=b'\x02\xff' * 4)),
                _ip(6, _tcp(5, 80, 0xff)), _ip(6, _tcp(80, 80, 0x02, src=GUEST_IP), src=GUEST_IP),
                _ip(1, _ping(3), src=GUEST_IP), _ip(1, _ping(3), src=b'\xff' * 4), _ip(1, _ping(3), src=bytes((224, 0, 0, 1)))):
        for _ in range(3):
            p.send(_eth(mac, 0x0800, bad))
    for kind in (0x0000, 0x0806, 0x86dd, 0x8100, 0x8847, 0xffff):
        p.send(_eth(mac, kind, b'\x41' * 10))
        p.send(_eth(BROADCAST, kind, b''))
    _after(vm, mark, "broken headers")


test_broken_headers.timeout = 90


def test_fragments(vm):
    mark = vm.mark()
    before = _used(vm)
    p = vm.peer
    for ident in range(100, 160):
        p.ip(17, b'A' * 64, ident=ident, frag=0x2000)                       # never completed
        p.ip(17, b'B' * 64, ident=ident, frag=0x2000 | 4)                   # overlaps the first
        p.ip(17, b'C' * 1400, ident=ident, frag=0x1fff)                     # ends beyond 65535
        p.ip(1, b'D' * 8, ident=ident + 1000, frag=1)                       # no first part
    for i in range(48):                                                     # a ping of almost 64 KB
        p.ip(1, (_ping(7, b'') if i == 0 else b'') + b'E' * (1392 - (8 if i == 0 else 0)), ident=9, frag=(0 if i == 47 else 0x2000) | (i * 174))
    _after(vm, mark, "fragments")
    time.sleep(25)                                                          # unfinished ones are dropped
    grown = _used(vm) - before
    check(grown < 64, "%d kB still held after the fragments" % grown)


test_fragments.timeout = 150


def test_floods(vm):
    mark = vm.mark()
    before = _used(vm)
    p, mac = vm.peer, vm.peer.guest_mac
    rng = random.Random(11)
    for i in range(600):                                                    # SYNs that are never completed
        p.ip(6, _tcp(1000 + i, 80, 0x02, seq=rng.randrange(1 << 32)))
    for i in range(600):                                                    # unasked ARP, also claiming the guest's address
        sender = GUEST_IP if i % 2 else bytes((10, 0, 2, rng.randrange(1, 250)))
        p.send(_eth(mac, 0x0806, struct.pack('!HHBBH', 1, 0x0800, 6, 4, 2) + ME_MAC + sender + mac + GUEST_IP))
    for i in range(300):
        p.ip(17, _udp(rng.randrange(1, 65535), rng.choice((53, 67, 68, 123, 9999)), bytes(rng.randrange(256) for _ in range(rng.randrange(0, 600)))))
    time.sleep(2)
    _after(vm, mark, "the floods")
    time.sleep(70)                                                          # half open connections give up
    grown = _used(vm) - before
    check(grown < 64, "%d kB still held after the floods" % grown)


test_floods.timeout = 240


def test_random_frames(vm):
    mark = vm.mark()
    p, mac = vm.peer, vm.peer.guest_mac
    rng = random.Random(23)
    for i in range(3000):
        noise = bytes(rng.randrange(256) for _ in range(rng.randrange(0, 1500)))
        if i % 3 == 0:
            p.send(noise)
        elif i % 3 == 1:
            p.send(_eth(mac, rng.choice((0x0800, 0x0806)), noise))
        else:                                                               # a sound IP header around noise
            p.ip(rng.choice((1, 6, 17)), noise[:1400])
        if i % 200 == 199:
            time.sleep(0.1)
    _after(vm, mark, "3000 random frames")
    vm.peer.stop = True


test_random_frames.timeout = 180
