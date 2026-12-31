#!/usr/bin/env python3
"""A disk with a volatile write cache, served to QEMU over NBD: for power-cut tests.

    from lossydisk import Disk
    disk = Disk(image_path, sock_path, rng)        # starts serving one QEMU connection; the size is the image's
    QEMU: -drive file=nbd+unix:///?socket=<sock_path>,if=none,format=raw,id=hd0
    disk.arm(n)              # sets disk.cut_at = n: disk.cut (threading.Event) is set when n writes wait unflushed
    ... kill QEMU ...
    unflushed = disk.power_cut(keep=0.5)    # each unflushed write survives with probability keep
    disk.dropped, disk.flushes               # counters
    disk.delay_next = 15     # hold back the next reply for 15 s; disk.delay_all = 12: every reply from now on
    disk.on_write = f        # f(offset, length) after a write is taken in; disk.on_flush = g: g() after a flush
    disk.before_flush = h    # h() when a flush arrives, before the pending writes are stored
    A callback that raises EOFError stops the disk there: no reply, nothing later is served.

A write is kept in memory until the guest sends a flush; reads see the pending writes. After power_cut()
the image file holds what a real drive would hold after losing its cache. One instance serves one QEMU
run; make a new one for the next boot. Uses a unix socket, no network port. Killing QEMU alone does not
test this: the host keeps everything QEMU wrote, flushed or not."""
import os, socket, struct, threading, time


class Disk:
    def __init__(self, image_path, sock_path, rng):
        image, sock = image_path, sock_path
        self.rng, self.size = rng, os.path.getsize(image)
        self.pending, self.flushes, self.dropped = [], 0, 0
        self.cut_at, self.cut = 0, threading.Event()
        self.delay_next, self.delay_all = 0, 0        # seconds to hold back the next reply / every reply (a slow or dead disk)
        self.on_write, self.on_flush, self.before_flush = None, None, None      # called by the serving thread, before the reply is sent
        self.f = open(image, "r+b")
        if os.path.exists(sock): os.remove(sock)
        self.srv = socket.socket(socket.AF_UNIX)
        self.srv.bind(sock)
        self.srv.listen(1)
        self.t = threading.Thread(target=self.serve, daemon=True)
        self.t.start()

    def arm(self, writes):
        self.cut_at = writes
        if len(self.pending) >= writes: self.cut.set()

    def recv(self, n):
        b = b""
        while len(b) < n:
            c = self.c.recv(n - len(b))
            if not c: raise EOFError
            b += c
        return b

    def serve(self):
        self.c, _ = self.srv.accept()
        try:
            self.c.sendall(b"NBDMAGICIHAVEOPT" + struct.pack(">H", 3))        # fixed newstyle, no zeroes
            self.recv(4)
            while True:                                                         # option haggling
                _, opt, n = struct.unpack(">QII", self.recv(16))
                self.recv(n)
                reply = lambda typ, data=b"": self.c.sendall(struct.pack(">QIII", 0x3e889045565a9, opt, typ, len(data)) + data)
                if opt == 7:                                                    # NBD_OPT_GO
                    reply(3, struct.pack(">HQH", 0, self.size, 1 | 4))      # export info: size, HAS_FLAGS | SEND_FLUSH
                    reply(1)
                    break
                reply(0x80000001)                                               # unsupported
            while True:
                _, _, typ, handle, off, n = struct.unpack(">IHHQQI", self.recv(28))
                data = b""
                if typ == 0:                                                    # read: the file plus pending writes
                    self.f.seek(off)
                    buf = bytearray(self.f.read(n))
                    for o, d in self.pending:
                        lo, hi = max(o, off), min(o + len(d), off + n)
                        if lo < hi: buf[lo - off:hi - off] = d[lo - o:hi - o]
                    data = bytes(buf)
                elif typ == 1:
                    self.pending.append((off, self.recv(n)))
                    if self.cut_at and len(self.pending) >= self.cut_at: self.cut.set()
                    if self.on_write: self.on_write(off, n)
                elif typ == 3:
                    if self.before_flush: self.before_flush()
                    self.store(1.0)
                    if self.on_flush: self.on_flush()
                elif typ == 2: break
                delay, self.delay_next = max(self.delay_next, self.delay_all), 0
                if delay: time.sleep(delay)
                self.c.sendall(struct.pack(">IIQ", 0x67446698, 0, handle) + data)
        except (EOFError, OSError):
            pass

    def store(self, keep):
        """Write the pending writes to the file, each with probability keep."""
        for o, d in self.pending:
            if self.rng.random() < keep:
                self.f.seek(o)
                self.f.write(d)
            else:
                self.dropped += 1
        self.pending = []
        self.f.flush()
        self.flushes += 1

    def power_cut(self, keep=0.5):
        self.t.join(5)
        unflushed = len(self.pending)
        self.store(keep)
        self.f.close()
        return unflushed
