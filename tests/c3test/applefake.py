"""A pretend MacBook Pro 2015 keyboard and trackpad (USB 05ac:0273) for QEMU's usb-redir device.

QEMU has no model of Apple's hardware, so this serves one over the usbredir protocol: a boot-class keyboard whose
report descriptor has an Fn bit, and a trackpad interface with the finger reports of bcm5974 on endpoint 0x83.
It checks that the driver (drivers/usb/usb_hid.c, usb_hid_apple.c) and the display server work together; it can't
tell whether the real hardware sends what is assumed here.

    pad = AppleFake()                                   # listens on 127.0.0.1
    vm.extra_args = pad.qemu_args()                     # then boot
    pad.wait_ready()
    pad.glide([(0, 3000)], 900, 0)                      # one finger, 9 mm to the right
"""
import socket
import struct
import threading
import time

HELLO, CONNECT, INTERFACES, ENDPOINTS, RESET = 0, 1, 4, 5, 3
SET_CONFIG, GET_CONFIG, CONFIG_STATUS, SET_ALT, GET_ALT, ALT_STATUS = 6, 7, 8, 9, 10, 11
START_INT, STOP_INT, INT_STATUS = 15, 16, 17
CONTROL, INTERRUPT = 100, 103
STALL = 4
CAPS = 1 << 1 | 1 << 4 | 1 << 5 | 1 << 6     # connect_device_version, ep_info_max_packet_size, 64-bit ids, 32-bit bulk

KBD_EP, PAD_EP = 0x81, 0x83
PAD_REPORT_HEADER, PAD_FINGER = 46, 30

# Report 1: 8 modifier bits, a constant byte, six keys, Fn (vendor page 0xff, usage 3) and 7 bits of padding
KBD_DESCRIPTOR = bytes([
    0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x85, 0x01,
    0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
    0x75, 0x08, 0x95, 0x01, 0x81, 0x01,
    0x75, 0x08, 0x95, 0x06, 0x15, 0x00, 0x25, 0x65, 0x05, 0x07, 0x19, 0x00, 0x29, 0x65, 0x81, 0x00,
    0x05, 0xff, 0x09, 0x03, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02,
    0x75, 0x07, 0x95, 0x01, 0x81, 0x01,
    0xc0])
PAD_DESCRIPTOR = bytes([0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0xc0])


def _interface(num, protocol, descriptor, ep, mps):
    return (struct.pack('<BBBBBBBBB', 9, 4, num, 0, 1, 3, 1, protocol, 0) +
            struct.pack('<BBHBBBH', 9, 0x21, 0x110, 0, 1, 0x22, len(descriptor)) +
            struct.pack('<BBBBHB', 7, 5, ep, 3, mps, 4))


def _configuration():
    body = _interface(0, 1, KBD_DESCRIPTOR, KBD_EP, 16) + _interface(1, 2, PAD_DESCRIPTOR, PAD_EP, 1024)
    return struct.pack('<BBHBBBBB', 9, 2, 9 + len(body), 2, 1, 0, 0xa0, 50) + body


DEVICE_DESCRIPTOR = struct.pack('<BBHBBBBHHHBBBB', 18, 1, 0x200, 0, 0, 0, 64, 0x05ac, 0x0273, 0x0100, 0, 0, 0, 1)


class AppleFake:
    def __init__(self):
        self.server = socket.socket()
        self.server.bind(('127.0.0.1', 0))
        self.server.listen(1)
        self.port = self.server.getsockname()[1]
        self.conn = None
        self.wide = False                # 64-bit packet ids, once both sides have said hello
        self.mode = bytes([2, 0])        # the trackpad's feature report 2; byte 1 = 1: finger reports
        self.listening = set()           # endpoints the guest polls
        self.lock = threading.Lock()
        self.gone = False
        threading.Thread(target=self._serve, daemon=True).start()

    def qemu_args(self):
        return ['-device', 'qemu-xhci,id=apple', '-chardev', 'socket,id=applefake,host=127.0.0.1,port=%d' % self.port,
                '-device', 'usb-redir,chardev=applefake,bus=apple.0']

    def close(self):
        self.gone = True
        for s in (self.conn, self.server):
            if s:
                s.close()

    def wait_ready(self, timeout=20.0):
        """Wait until the guest polls both endpoints, with the trackpad switched to finger reports."""
        end = time.time() + timeout
        while not (self.listening >= {KBD_EP, PAD_EP} and self.mode[1] == 1):
            if time.time() > end:
                raise TimeoutError('the guest polls %s, mode %s' % (sorted(self.listening), self.mode.hex()))
            time.sleep(0.05)

    # ------------------------------------------------------------------ what a test does with it
    def keys(self, usages=(), mods=0, fn=False):
        k = bytes(usages) + bytes(6 - len(usages))
        self._interrupt(KBD_EP, bytes([1, mods, 0]) + k + bytes([fn]))

    def tap_key(self, usage, mods=0, fn=False):
        self.keys((usage,), mods, fn)
        time.sleep(0.02)
        self.keys(fn=False)
        time.sleep(0.02)

    def fingers(self, at, pressed=False):
        """One report: at is [(x, y)] in pad units (about 1/100 mm; y grows toward the user)."""
        r = bytearray(PAD_REPORT_HEADER + PAD_FINGER * len(at))
        r[31] = pressed
        for k, (x, y) in enumerate(at):
            p = PAD_REPORT_HEADER + 2 + PAD_FINGER * k
            struct.pack_into('<hh', r, p + 2, x, 6600 - y)
            struct.pack_into('<h', r, p + 16, 500)
        self._interrupt(PAD_EP, bytes(r))

    def glide(self, at, dx, dy, steps=12, every=0.012, lift=True):
        """The fingers at `at` move together by (dx, dy), then leave."""
        for i in range(steps + 1):
            self.fingers([(x + dx * i // steps, y + dy * i // steps) for x, y in at])
            time.sleep(every)
        if lift:
            self.fingers([])
            time.sleep(every)

    def tap(self, fingers=1):
        at = [(1000 + 1200 * k, 3000) for k in range(fingers)]
        self.fingers(at)
        time.sleep(0.02)
        self.fingers([])

    # ------------------------------------------------------------------ usbredir
    def _send(self, kind, ident, body):
        head = struct.pack('<IIQ' if self.wide else '<III', kind, len(body), ident)
        with self.lock:
            self.conn.sendall(head + body)

    def _interrupt(self, ep, data):
        if ep in self.listening:
            self._send(INTERRUPT, 0, struct.pack('<BBH', ep, 0, len(data)) + data)

    def _recv(self, n):
        b = b''
        while len(b) < n:
            d = self.conn.recv(n - len(b))
            if not d:
                raise ConnectionError('QEMU left')
            b += d
        return b

    def _serve(self):
        try:
            self.conn, _ = self.server.accept()
            self._send(HELLO, 0, b'c3test apple fake'.ljust(64, b'\0') + struct.pack('<I', CAPS))
            while True:
                fmt = '<IIQ' if self.wide else '<III'
                kind, length, ident = struct.unpack(fmt, self._recv(struct.calcsize(fmt)))
                self._handle(kind, ident, self._recv(length))
        except (OSError, ConnectionError):
            if not self.gone:
                self.listening = set()

    def _announce(self):
        endpoints = [0, 0x80, KBD_EP, PAD_EP]
        index = lambda e: (e & 15) + (16 if e & 0x80 else 0)
        types, interval, iface, mps = [255] * 32, [0] * 32, [0] * 32, [0] * 32
        for e, t, i, m in zip(endpoints, (0, 0, 3, 3), (0, 0, 0, 1), (64, 64, 16, 1024)):
            types[index(e)], interval[index(e)], iface[index(e)], mps[index(e)] = t, 4 if t == 3 else 0, i, m
        self._send(ENDPOINTS, 0, bytes(types) + bytes(interval) + bytes(iface) + struct.pack('<32H', *mps))
        cols = [bytes(c).ljust(32, b'\0') for c in ((0, 1), (3, 3), (1, 1), (1, 2))]
        self._send(INTERFACES, 0, struct.pack('<I', 2) + b''.join(cols))

    def _handle(self, kind, ident, body):
        if kind == HELLO:
            self.wide = len(body) >= 68 and bool(struct.unpack_from('<I', body, 64)[0] & 1 << 5)
            self._announce()
            self._send(CONNECT, 0, struct.pack('<BBBBHHH', 2, 0, 0, 0, 0x05ac, 0x0273, 0x0100))
        elif kind == SET_CONFIG:
            self._announce()
            self._send(CONFIG_STATUS, ident, bytes([0, body[0]]))
        elif kind == GET_CONFIG:
            self._send(CONFIG_STATUS, ident, bytes([0, 1]))
        elif kind in (SET_ALT, GET_ALT):
            self._send(ALT_STATUS, ident, bytes([0, body[0], 0]))
        elif kind == START_INT:
            self.listening = self.listening | {body[0]}
            self._send(INT_STATUS, ident, bytes([0, body[0]]))
        elif kind == STOP_INT:
            self.listening = self.listening - {body[0]}
            self._send(INT_STATUS, ident, bytes([0, body[0]]))
        elif kind == CONTROL:
            self._control(ident, body)

    def _control(self, ident, body):
        ep, request, rtype, _, value, index, length = struct.unpack_from('<BBBBHHH', body)
        data, status = b'', 0
        if request == 6 and rtype & 0x80:                                  # GET_DESCRIPTOR
            what = value >> 8
            if what == 1:
                data = DEVICE_DESCRIPTOR
            elif what == 2:
                data = _configuration()
            elif what == 0x22:
                data = KBD_DESCRIPTOR if index == 0 else PAD_DESCRIPTOR
            else:
                status = STALL
        elif request == 1 and rtype == 0xa1 and value == 0x0302:            # GET_REPORT: the mode
            data = self.mode
        elif request == 9 and rtype == 0x21 and value == 0x0302:            # SET_REPORT: the mode
            self.mode = bytes(body[10:12])
        elif rtype & 0x80:
            status = STALL
        data = data[:length]
        done = len(data) if rtype & 0x80 else length
        self._send(CONTROL, ident, struct.pack('<BBBBHHH', ep, request, rtype, status, value, index, done) + data)
