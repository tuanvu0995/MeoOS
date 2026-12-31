"""Minimal SSH-2 client for testing MeoOS sshd. Standard library only.

Implements just what the MeoOS server speaks: curve25519-sha256, ssh-ed25519,
chacha20-poly1305@openssh.com, password auth, one session channel. Every step can be
driven by hand so that tests can send malformed or out-of-order messages.
This is test code: it is slow, not constant time, and must not be used as a real client.
"""
import hashlib, os, socket, struct, time

# ---- primitives ---------------------------------------------------------------------------
def _rotl(v, n): return ((v << n) & 0xffffffff) | (v >> (32 - n))

def _chacha_block(key, counter, nonce):
    """DJB ChaCha20: 64-bit little-endian block counter, 64-bit nonce."""
    init = list(struct.unpack('<4I', b'expand 32-byte k')) + list(struct.unpack('<8I', key)) + \
           [counter & 0xffffffff, counter >> 32] + list(struct.unpack('<2I', nonce))
    x = init[:]
    def qr(a, b, c, d):
        x[a] = (x[a] + x[b]) & 0xffffffff; x[d] = _rotl(x[d] ^ x[a], 16)
        x[c] = (x[c] + x[d]) & 0xffffffff; x[b] = _rotl(x[b] ^ x[c], 12)
        x[a] = (x[a] + x[b]) & 0xffffffff; x[d] = _rotl(x[d] ^ x[a], 8)
        x[c] = (x[c] + x[d]) & 0xffffffff; x[b] = _rotl(x[b] ^ x[c], 7)
    for _ in range(10):
        qr(0, 4, 8, 12); qr(1, 5, 9, 13); qr(2, 6, 10, 14); qr(3, 7, 11, 15)
        qr(0, 5, 10, 15); qr(1, 6, 11, 12); qr(2, 7, 8, 13); qr(3, 4, 9, 14)
    return struct.pack('<16I', *[(x[i] + init[i]) & 0xffffffff for i in range(16)])

def chacha20(key, nonce, counter, data):
    out = bytearray()
    for i in range(0, len(data), 64):
        ks = _chacha_block(key, counter + i // 64, nonce)
        out += bytes(a ^ b for a, b in zip(data[i:i + 64], ks))
    return bytes(out)

def poly1305(key, msg):
    r = int.from_bytes(key[:16], 'little') & 0x0ffffffc0ffffffc0ffffffc0fffffff
    s = int.from_bytes(key[16:], 'little')
    p = (1 << 130) - 5
    acc = 0
    for i in range(0, len(msg), 16):
        acc = (acc + int.from_bytes(msg[i:i + 16] + b'\x01', 'little')) * r % p
    return ((acc + s) & ((1 << 128) - 1)).to_bytes(16, 'little')

_P = 2 ** 255 - 19

def x25519(k, u):
    k = bytearray(k); k[0] &= 248; k[31] &= 127; k[31] |= 64
    k = int.from_bytes(k, 'little')
    x1 = int.from_bytes(u, 'little') & ((1 << 255) - 1)
    x2, z2, x3, z3, swap = 1, 0, x1, 1, 0
    for t in range(254, -1, -1):
        kt = (k >> t) & 1
        if swap ^ kt: x2, x3, z2, z3 = x3, x2, z3, z2
        swap = kt
        a = (x2 + z2) % _P; aa = a * a % _P; b = (x2 - z2) % _P; bb = b * b % _P
        e = (aa - bb) % _P; c = (x3 + z3) % _P; d = (x3 - z3) % _P
        da = d * a % _P; cb = c * b % _P
        x3 = (da + cb) ** 2 % _P; z3 = x1 * (da - cb) ** 2 % _P
        x2 = aa * bb % _P; z2 = e * (aa + 121665 * e) % _P
    if swap: x2, x3, z2, z3 = x3, x2, z3, z2
    return (x2 * pow(z2, _P - 2, _P) % _P).to_bytes(32, 'little')

X25519_BASE = (9).to_bytes(32, 'little')

# Ed25519 verification (RFC 8032), extended coordinates
_L = 2 ** 252 + 27742317777372353535851937790883648493
_D = -121665 * pow(121666, _P - 2, _P) % _P
_I = pow(2, (_P - 1) // 4, _P)

def _ed_add(A, B):
    x1, y1, z1, t1 = A; x2, y2, z2, t2 = B
    a = (y1 - x1) * (y2 - x2) % _P; b = (y1 + x1) * (y2 + x2) % _P
    c = 2 * t1 * t2 * _D % _P; d = 2 * z1 * z2 % _P
    e, f, g, h = b - a, d - c, d + c, b + a
    return (e * f % _P, g * h % _P, f * g % _P, e * h % _P)

def _ed_mul(s, A):
    Q = (0, 1, 1, 0)
    while s:
        if s & 1: Q = _ed_add(Q, A)
        A = _ed_add(A, A); s >>= 1
    return Q

def _ed_decode(b):
    y = int.from_bytes(b, 'little'); sign = y >> 255; y &= (1 << 255) - 1
    if y >= _P: return None
    x2 = (y * y - 1) * pow(_D * y * y + 1, _P - 2, _P) % _P
    x = pow(x2, (_P + 3) // 8, _P)
    if (x * x - x2) % _P: x = x * _I % _P
    if (x * x - x2) % _P: return None
    if x == 0 and sign: return None
    if x & 1 != sign: x = _P - x
    return (x, y, 1, x * y % _P)

_BY = 4 * pow(5, _P - 2, _P) % _P
_B = _ed_decode(_BY.to_bytes(32, 'little'))

def ed25519_verify(pk, msg, sig):
    if len(pk) != 32 or len(sig) != 64: return False
    A = _ed_decode(pk); R = _ed_decode(sig[:32])
    s = int.from_bytes(sig[32:], 'little')
    if A is None or R is None or s >= _L: return False
    h = int.from_bytes(hashlib.sha512(sig[:32] + pk + msg).digest(), 'little') % _L
    l = _ed_mul(s, _B); r = _ed_add(R, _ed_mul(h, A))
    return (l[0] * r[2] - r[0] * l[2]) % _P == 0 and (l[1] * r[2] - r[1] * l[2]) % _P == 0

def ed25519_keypair(seed):
    """(secret seed, public key) from a 32 byte seed, RFC 8032. Test use only."""
    h = hashlib.sha512(seed).digest(); a = bytearray(h[:32]); a[0] &= 248; a[31] &= 127; a[31] |= 64
    A = _ed_mul(int.from_bytes(a, 'little'), _B)
    zi = pow(A[2], _P - 2, _P); x = A[0] * zi % _P; y = A[1] * zi % _P
    return seed, (y | ((x & 1) << 255)).to_bytes(32, 'little')

def ed25519_sign(seed, msg):
    h = hashlib.sha512(seed).digest(); a = bytearray(h[:32]); a[0] &= 248; a[31] &= 127; a[31] |= 64
    a = int.from_bytes(a, 'little'); pk = ed25519_keypair(seed)[1]
    def enc(Pt):
        zi = pow(Pt[2], _P - 2, _P); x = Pt[0] * zi % _P; y = Pt[1] * zi % _P
        return (y | ((x & 1) << 255)).to_bytes(32, 'little')
    r = int.from_bytes(hashlib.sha512(h[32:] + msg).digest(), 'little') % _L
    R = enc(_ed_mul(r, _B))
    k = int.from_bytes(hashlib.sha512(R + pk + msg).digest(), 'little') % _L
    return R + ((r + k * a) % _L).to_bytes(32, 'little')

# ---- wire helpers ---------------------------------------------------------------------------
def u32(v): return struct.pack('>I', v & 0xffffffff)
def sstr(b):
    if isinstance(b, str): b = b.encode()
    return u32(len(b)) + b
def mpint(raw):
    raw = raw.lstrip(b'\0')
    if raw and raw[0] & 0x80: raw = b'\0' + raw
    return sstr(raw)

class Reader:
    def __init__(self, b): self.b, self.i = b, 0
    def u8(self): self.i += 1; return self.b[self.i - 1]
    def u32(self): self.i += 4; return struct.unpack('>I', self.b[self.i - 4:self.i])[0]
    def string(self): n = self.u32(); self.i += n; return self.b[self.i - n:self.i]

(DISCONNECT, IGNORE, UNIMPLEMENTED, DEBUG, SERVICE_REQUEST, SERVICE_ACCEPT) = (1, 2, 3, 4, 5, 6)
(KEXINIT, NEWKEYS, KEX_ECDH_INIT, KEX_ECDH_REPLY) = (20, 21, 30, 31)
(USERAUTH_REQUEST, USERAUTH_FAILURE, USERAUTH_SUCCESS, USERAUTH_BANNER) = (50, 51, 52, 53)
USERAUTH_PK_OK = 60
(GLOBAL_REQUEST, REQUEST_SUCCESS, REQUEST_FAILURE) = (80, 81, 82)
(CHANNEL_OPEN, CHANNEL_OPEN_CONFIRMATION, CHANNEL_OPEN_FAILURE, CHANNEL_WINDOW_ADJUST, CHANNEL_DATA,
 CHANNEL_EXTENDED_DATA, CHANNEL_EOF, CHANNEL_CLOSE, CHANNEL_REQUEST, CHANNEL_SUCCESS, CHANNEL_FAILURE) = range(90, 101)

KEX_ALGS = 'curve25519-sha256,kex-strict-c-v00@openssh.com'
CIPHER = 'chacha20-poly1305@openssh.com'

def kexinit_payload(kex=KEX_ALGS, hostkey='ssh-ed25519', c2s=CIPHER, s2c=CIPHER, mac='hmac-sha2-256',
                    comp='none', lang='', first_follows=0, cookie=None):
    return (bytes([KEXINIT]) + (cookie or os.urandom(16)) + sstr(kex) + sstr(hostkey) + sstr(c2s) + sstr(s2c) +
            sstr(mac) + sstr(mac) + sstr(comp) + sstr(comp) + sstr(lang) + sstr(lang) + bytes([first_follows]) + u32(0))

class Closed(Exception): pass

class SSH:
    def __init__(self, host='127.0.0.1', port=22, timeout=10.0, banner=b'SSH-2.0-c3audit_1.0'):
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.sock.settimeout(timeout)
        self.banner = banner
        self.seq_out = self.seq_in = 0
        self.key_out = self.key_in = None       # 64 bytes each once NEWKEYS was sent/received
        self.strict = True
        self.server_banner = self.session_id = self.host_pk = None
        self.remote_chan = 0
        self.rbuf = b''

    # -- raw socket --
    def raw_send(self, data): self.sock.sendall(data)
    def raw_recv_exact(self, n):
        while len(self.rbuf) < n:
            d = self.sock.recv(65536)
            if not d: raise Closed('connection closed by server')
            self.rbuf += d
        out, self.rbuf = self.rbuf[:n], self.rbuf[n:]
        return out
    def close(self):
        try: self.sock.close()
        except OSError: pass

    def is_closed(self, wait=3.0):
        """True if the server closed (or reset) the connection within 'wait' seconds."""
        self.sock.settimeout(wait)
        try:
            while True:
                d = self.sock.recv(65536)
                if not d: return True
        except socket.timeout: return False
        except OSError: return True

    def exchange_banners(self):
        self.raw_send(self.banner + b'\r\n')
        line = b''
        while not line.endswith(b'\n'): line += self.raw_recv_exact(1)
        self.server_banner = line.rstrip(b'\r\n')
        return self.server_banner

    # -- binary packet protocol --
    def build_packet(self, payload, pad=None, plen=None, bad_mac=False):
        enc = self.key_out is not None
        if pad is None:
            unit = 1 + len(payload) + (0 if enc else 4)
            pad = 8 - unit % 8
            if pad < 4: pad += 8
        padding = os.urandom(pad) if isinstance(pad, int) else pad
        body = bytes([len(padding) & 0xff]) + payload + padding
        length = u32(len(body) if plen is None else plen)
        if not enc: return length + body
        nonce = struct.pack('>Q', self.seq_out)
        elen = chacha20(self.key_out[32:], nonce, 0, length)
        ebody = chacha20(self.key_out[:32], nonce, 1, body)
        tag = poly1305(chacha20(self.key_out[:32], nonce, 0, bytes(32)), elen + ebody)
        if bad_mac: tag = bytes([tag[0] ^ 1]) + tag[1:]
        return elen + ebody + tag

    def send_packet(self, payload, **kw):
        pkt = self.build_packet(payload, **kw)
        self.seq_out = (self.seq_out + 1) & 0xffffffff
        self.raw_send(pkt)

    def recv_packet(self):
        head = self.raw_recv_exact(4)
        if self.key_in is None:
            n = struct.unpack('>I', head)[0]
            if n > 100000: raise ValueError('absurd packet length from server: %d' % n)
            body = self.raw_recv_exact(n)
        else:
            nonce = struct.pack('>Q', self.seq_in)
            n = struct.unpack('>I', chacha20(self.key_in[32:], nonce, 0, head))[0]
            if n > 100000: raise ValueError('absurd packet length from server: %d' % n)
            ebody = self.raw_recv_exact(n); tag = self.raw_recv_exact(16)
            if poly1305(chacha20(self.key_in[:32], nonce, 0, bytes(32)), head + ebody) != tag:
                raise ValueError('bad MAC from server')
            body = chacha20(self.key_in[:32], nonce, 1, ebody)
        self.seq_in = (self.seq_in + 1) & 0xffffffff
        return body[1:len(body) - body[0]]

    def recv_msg(self, skip=(IGNORE, DEBUG)):
        while True:
            p = self.recv_packet()
            if p[0] not in skip: return p

    # -- key exchange, in steps so tests can interleave their own packets --
    def kex_send_init(self, payload=None):
        self.my_kexinit = payload if payload is not None else kexinit_payload()
        self.send_packet(self.my_kexinit)
    def kex_recv_init(self):
        self.srv_kexinit = self.recv_packet()
        assert self.srv_kexinit[0] == KEXINIT, 'expected KEXINIT, got %d' % self.srv_kexinit[0]
        r = Reader(self.srv_kexinit[17:])
        self.srv_kex_algs = r.string().decode().split(',')
    def kex_send_ecdh(self, pub=None):
        self.eph = os.urandom(32)
        self.q_c = pub if pub is not None else x25519(self.eph, X25519_BASE)
        self.send_packet(bytes([KEX_ECDH_INIT]) + sstr(self.q_c))
    def kex_recv_reply(self, verify=True):
        p = self.recv_packet()
        assert p[0] == KEX_ECDH_REPLY, 'expected KEX_ECDH_REPLY, got %d' % p[0]
        r = Reader(p[1:]); ks = r.string(); q_s = r.string(); sigblob = r.string()
        shared = x25519(self.eph, q_s)
        self.k = mpint(shared)       # RFC 8731: the 32 bytes are read as big-endian
        h = hashlib.sha256(sstr(self.banner) + sstr(self.server_banner) + sstr(self.my_kexinit) +
                           sstr(self.srv_kexinit) + sstr(ks) + sstr(self.q_c) + sstr(q_s) + self.k).digest()
        self.H = h
        if self.session_id is None: self.session_id = h
        kr = Reader(ks); assert kr.string() == b'ssh-ed25519'; self.host_pk = kr.string()
        sr = Reader(sigblob); assert sr.string() == b'ssh-ed25519'; sig = sr.string()
        self.sig_ok = ed25519_verify(self.host_pk, h, sig) if verify else None
        if verify: assert self.sig_ok, 'host key signature over the exchange hash does not verify'
    def _derive(self, letter):
        k1 = hashlib.sha256(self.k + self.H + letter + self.session_id).digest()
        return k1 + hashlib.sha256(self.k + self.H + k1).digest()
    def kex_recv_newkeys(self):
        p = self.recv_packet(); assert p[0] == NEWKEYS, 'expected NEWKEYS, got %d' % p[0]
        self.key_in = self._derive(b'D')
        if self.strict: self.seq_in = 0
    def kex_send_newkeys(self):
        self.send_packet(bytes([NEWKEYS]))
        self.key_out = self._derive(b'C')
        if self.strict: self.seq_out = 0

    def handshake(self, verify=True):
        self.exchange_banners()
        self.kex_send_init(); self.kex_recv_init()
        self.kex_send_ecdh(); self.kex_recv_reply(verify)
        self.kex_recv_newkeys(); self.kex_send_newkeys()
        return self

    # -- auth and channel --
    def service(self, name='ssh-userauth'):
        self.send_packet(bytes([SERVICE_REQUEST]) + sstr(name))
        p = self.recv_msg(); assert p[0] == SERVICE_ACCEPT, 'expected SERVICE_ACCEPT, got %d' % p[0]
    def auth_password(self, user, pw, service='ssh-connection'):
        self.send_packet(bytes([USERAUTH_REQUEST]) + sstr(user) + sstr(service) + sstr('password') + b'\0' + sstr(pw))
        while True:
            p = self.recv_msg()
            if p[0] != USERAUTH_BANNER: return p[0] == USERAUTH_SUCCESS
    def pk_request(self, user, seed, has_sig=True, session_id=None, service='ssh-connection', alg='ssh-ed25519',
                   blob=None, sig_blob=None, sig_len_delta=0):
        """Send a publickey USERAUTH_REQUEST. Returns the server's first reply message type."""
        pk = ed25519_keypair(seed)[1]
        blob = blob if blob is not None else sstr('ssh-ed25519') + sstr(pk)
        head = bytes([USERAUTH_REQUEST]) + sstr(user) + sstr(service) + sstr('publickey') + bytes([1 if has_sig else 0]) + sstr(alg) + sstr(blob)
        if has_sig:
            sid = session_id if session_id is not None else self.session_id
            sig = ed25519_sign(seed, sstr(sid) + head)
            sb = sig_blob if sig_blob is not None else sstr('ssh-ed25519') + sstr(sig[:64 + sig_len_delta] if sig_len_delta <= 0 else sig + b'\0' * sig_len_delta)
            head += sstr(sb)
        self.send_packet(head)
        return self.recv_msg()[0]
    def login(self, user, pw):
        self.handshake(); self.service()
        if not self.auth_password(user, pw): raise RuntimeError('login failed')
        return self
    def open_session(self, window=1 << 20, maxp=32768, sender=7):
        self.send_packet(bytes([CHANNEL_OPEN]) + sstr('session') + u32(sender) + u32(window) + u32(maxp))
        p = self.recv_msg(); assert p[0] == CHANNEL_OPEN_CONFIRMATION, 'channel open refused (%d)' % p[0]
        r = Reader(p[1:]); r.u32(); self.remote_chan = r.u32()
    def request(self, kind, extra=b'', want_reply=True):
        self.send_packet(bytes([CHANNEL_REQUEST]) + u32(self.remote_chan) + sstr(kind) + bytes([want_reply]) + extra)
    def read_output(self, limit=30.0):
        """Collect channel data until the channel closes; returns (bytes, exit_status or None)."""
        out, status, end = b'', None, time.time() + limit
        self.sock.settimeout(limit)
        while time.time() < end:
            try: p = self.recv_msg()
            except (Closed, OSError): break
            if p[0] == CHANNEL_DATA: r = Reader(p[1:]); r.u32(); out += r.string()
            elif p[0] == CHANNEL_REQUEST:
                r = Reader(p[1:]); r.u32()
                if r.string() == b'exit-status': r.u8(); status = r.u32()
            elif p[0] in (CHANNEL_CLOSE, DISCONNECT): break
        return out, status
    def exec(self, cmd, limit=30.0):
        self.open_session(); self.request('exec', sstr(cmd))
        return self.read_output(limit)

def run_command(port, user, pw, cmd, timeout=20.0):
    s = SSH(port=port, timeout=timeout)
    try:
        s.login(user, pw)
        return s.exec(cmd, timeout)[0].decode(errors='replace')
    finally: s.close()

def selftest():
    """Check the primitives against RFC test vectors."""
    k = bytes.fromhex('a546e36bf0527c9d3b16154b82465edd62144c0ac1fc5a18506a2244ba449ac4')
    u = bytes.fromhex('e6db6867583030db3594c1a424b15f7c726624ec26b3353b10a903a6d0ab1c4c')
    assert x25519(k, u).hex() == 'c3da55379de9c6908e94ea4df28d084f32eccf03491c71f754b4075577a28552'
    pk = bytes.fromhex('3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c')
    sig = bytes.fromhex('92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da'
                        '085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00')
    assert ed25519_verify(pk, b'\x72', sig) and not ed25519_verify(pk, b'\x73', sig)
    key = bytes.fromhex('85d6be7857556d337f4452fe42d506a80103808afb0db2fd4abff6af4149f51b')
    assert poly1305(key, b'Cryptographic Forum Research Group').hex() == 'a8061dc1305136c6c22b8baf0c0127a9'
    # ChaCha20 (DJB) all-zero key and nonce, first keystream block
    assert chacha20(bytes(32), bytes(8), 0, bytes(8)).hex() == '76b8e0ada0f13d90'
    return True

if __name__ == '__main__':
    print('primitives ok' if selftest() else 'FAIL')
