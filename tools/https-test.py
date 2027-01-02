#!/usr/bin/env python3
"""Test HTTPS in QEMU against local servers with test certificates (see docs/network/https.md).

    python3 tools/https-test.py [build dir]        default build dir: build-arm64
    ARCH=amd64 python3 tools/https-test.py [dir]   the amd64 build (default: build-amd64)
    PORT=52900 python3 tools/https-test.py         first of the 13 TCP ports used on this computer

Needs: qemu-system-aarch64 or qemu-system-x86_64, the openssl command, and a Python whose ssl module has TLS 1.3 (the TLS 1.3 only
case is skipped otherwise). No internet access is needed: the guest reaches the servers at 10.0.2.2.

What it does: makes a test CA and server certificates (good, wrong host, expired, not valid yet, self-signed,
signed by an unknown CA), serves them on separate ports, boots MeoOS twice (with and without an entropy device)
on a scratch disk image and runs wget in the guest. The test CA is installed in the guest as
/etc/ssl/roots.c3ca, which also exercises the rules for that file.
"""
import hashlib, http.server, os, re, select, shutil, socket, ssl, subprocess, sys, tempfile, threading, time

HERE = os.path.dirname(os.path.abspath(__file__))
AMD64 = os.environ.get("ARCH") == "amd64"
BUILD = sys.argv[1] if len(sys.argv) > 1 else "build-amd64" if AMD64 else "build-arm64"
PORT = int(os.environ.get("PORT", "52900"))
HOST = "10.0.2.2"           # this computer, seen from the guest (QEMU user networking)
BIG = bytes(range(256)) * 2048          # 512 KB body
SILENT = 11             # port offset of a server that takes the connection and never answers
RECORD = 12             # port offset of a server that keeps the random bytes of each TLS ClientHello
hellos = []

# name: (port offset, certificate, TLS versions)
SERVERS = {
    "good":       (1, "good", None),
    "wronghost":  (2, "wronghost", None),
    "expired":    (3, "expired", None),
    "future":     (4, "future", None),
    "selfsigned": (5, "selfsigned", None),
    "unknownca":  (6, "unknownca", None),
    "tls12":      (7, "good", ssl.TLSVersion.TLSv1_2),
    "tls13":      (8, "good", ssl.TLSVersion.TLSv1_3),
    "tls11":      (9, "good", ssl.TLSVersion.TLSv1_1),
    "rsa":        (10, "rsa", None),
}


def run(*cmd, **kw):
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, **kw)
    if r.returncode:
        sys.exit("command failed: %s\n%s" % (" ".join(cmd), r.stdout.decode()))


def make_certs(d):
    """A CA, a second CA nobody trusts, and the server certificates. Returns the directory."""
    # Every subject comes from -subj. The [dn] section stays empty and without "prompt = no": LibreSSL (the
    # openssl of macOS) would otherwise take the subject from the configuration and ignore -subj, and every
    # certificate would carry the same name.
    conf = os.path.join(d, "ca.cnf")
    open(conf, "w").write("""
[req]
distinguished_name = dn
[dn]
[v3_ca]
basicConstraints = critical,CA:TRUE
keyUsage = critical,keyCertSign,cRLSign
[ca]
default_ca = myca
[myca]
new_certs_dir = %(d)s/new
database = %(d)s/index.txt
serial = %(d)s/serial
default_md = sha256
policy = anything
unique_subject = no
copy_extensions = none
[anything]
commonName = supplied
[ip]
basicConstraints = CA:FALSE
subjectAltName = IP:%(host)s
extendedKeyUsage = serverAuth
[othername]
basicConstraints = CA:FALSE
subjectAltName = DNS:other.c3os.example
extendedKeyUsage = serverAuth
""" % {"d": d, "host": HOST})
    os.mkdir(os.path.join(d, "new"))
    open(os.path.join(d, "index.txt"), "w").close()
    open(os.path.join(d, "serial"), "w").write("1000\n")
    p = lambda n: os.path.join(d, n)

    def key(name, rsa=False):
        if rsa:
            run("openssl", "genrsa", "-out", p(name + ".key"), "2048")
        else:
            run("openssl", "ecparam", "-name", "prime256v1", "-genkey", "-noout", "-out", p(name + ".key"))

    for ca in ("ca", "ca2"):
        key(ca)
        run("openssl", "req", "-new", "-x509", "-key", p(ca + ".key"), "-out", p(ca + ".pem"), "-days", "3650",
            "-config", conf, "-extensions", "v3_ca", "-subj", "/CN=MeoOS test " + ca)

    def issue(name, ext, start, end, ca="ca", rsa=False):
        key(name, rsa)
        run("openssl", "req", "-new", "-key", p(name + ".key"), "-out", p(name + ".csr"), "-config", conf,
            "-subj", "/CN=" + name)
        run("openssl", "ca", "-batch", "-config", conf, "-cert", p(ca + ".pem"), "-keyfile", p(ca + ".key"),
            "-in", p(name + ".csr"), "-out", p(name + ".pem"), "-extensions", ext, "-notext",
            "-startdate", start, "-enddate", end)

    issue("good", "ip", "20260101000000Z", "20360101000000Z")
    issue("rsa", "ip", "20260101000000Z", "20360101000000Z", rsa=True)
    issue("wronghost", "othername", "20260101000000Z", "20360101000000Z")
    issue("expired", "ip", "20200101000000Z", "20210101000000Z")
    issue("future", "ip", "20350101000000Z", "20360101000000Z")
    issue("unknownca", "ip", "20260101000000Z", "20360101000000Z", ca="ca2")
    key("selfsigned")
    run("openssl", "req", "-new", "-x509", "-key", p("selfsigned.key"), "-out", p("selfsigned.pem"), "-days", "3650",
        "-config", conf, "-extensions", "ip", "-subj", "/CN=selfsigned")
    run(sys.executable, os.path.join(HERE, "mkcabundle.py"), p("ca.pem"), p("roots.c3ca"))
    return d


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    certs = None

    def log_message(self, *a):
        pass

    def reply(self, code, body=b"", headers=()):
        self.send_response(code)
        for k, v in headers:
            self.send_header(k, v)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        good = "https://%s:%d" % (HOST, PORT + 1)
        if self.path == "/hello":
            self.reply(200, b"hello from the test server\n")
        elif self.path == "/roots.c3ca":
            self.reply(200, open(os.path.join(self.certs, "roots.c3ca"), "rb").read())
        elif self.path == "/big":
            self.reply(200, BIG)
        elif self.path == "/chunked":
            self.send_response(200)
            self.send_header("Transfer-Encoding", "chunked")
            self.send_header("Connection", "close")
            self.end_headers()
            for part in (b"chunked ", b"body ", b"works\n"):
                self.wfile.write(b"%x\r\n%s\r\n" % (len(part), part))
            self.wfile.write(b"0\r\n\r\n")
        elif self.path == "/to-https":
            self.reply(302, headers=[("Location", good + "/hello")])
        elif self.path == "/relative":
            self.reply(301, headers=[("Location", "/hello")])
        elif self.path == "/to-http":
            self.reply(302, headers=[("Location", "http://%s:%d/hello" % (HOST, PORT))])
        elif self.path == "/loop":
            self.reply(302, headers=[("Location", "/loop")])
        elif self.path == "/short":                     # ends before the announced length
            self.send_response(200)
            self.send_header("Content-Length", "1000")
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(b"too short\n")
            self.close_connection = True
        elif self.path == "/missing":
            self.reply(404, b"nothing here\n")
        else:
            self.reply(404)


def serve(certs):
    Handler.certs = certs
    skipped = []
    plain = http.server.ThreadingHTTPServer(("127.0.0.1", PORT), Handler)
    threading.Thread(target=plain.serve_forever, daemon=True).start()
    for name, (off, cert, version) in SERVERS.items():
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.load_cert_chain(os.path.join(certs, cert + ".pem"), os.path.join(certs, cert + ".key"))
        if version is not None:
            try:
                if version == ssl.TLSVersion.TLSv1_3 and not ssl.HAS_TLSv1_3:
                    raise ValueError
                ctx.minimum_version = version
                ctx.maximum_version = version
                if version == ssl.TLSVersion.TLSv1_1:
                    ctx.set_ciphers("ALL:@SECLEVEL=0")
            except (ValueError, ssl.SSLError):
                skipped.append(name)
                continue
        srv = http.server.ThreadingHTTPServer(("127.0.0.1", PORT + off), Handler)
        srv.socket = ctx.wrap_socket(srv.socket, server_side=True)
        threading.Thread(target=srv.serve_forever, daemon=True).start()
    return skipped


class Guest:
    """MeoOS in QEMU with the shell on a pipe."""

    def __init__(self, disk, entropy=True, clock=True):
        if AMD64:
            # "max" has RDRAND and RDSEED: a machine without an entropy source has neither them nor virtio-rng
            cmd = ["qemu-system-x86_64", "-M", "q35", "-cpu", "max" if entropy else "max,-rdrand,-rdseed",
                   "-m", "256M", "-kernel", os.path.join(BUILD, "c3os.bin"), "-vga", "none", "-device", "ramfb",
                   "-drive", "file=%s,if=none,format=raw,id=hd0" % disk, "-device", "virtio-blk-pci,drive=hd0",
                   "-netdev", "user,id=n0", "-device", "virtio-net-pci,netdev=n0"]
            rng = "virtio-rng-pci"
        else:
            cmd = ["qemu-system-aarch64", "-M", "virt,gic-version=2", "-cpu", "cortex-a57", "-m", "128M",
                   "-kernel", os.path.join(BUILD, "c3os.elf"), "-device", "ramfb",
                   "-global", "virtio-mmio.force-legacy=false",
                   "-drive", "file=%s,if=none,format=raw,id=hd0" % disk, "-device", "virtio-blk-device,drive=hd0",
                   "-netdev", "user,id=n0", "-device", "virtio-net-device,netdev=n0"]
            rng = "virtio-rng-device"
        cmd += ["-smp", os.environ.get("QEMU_SMP", "1"), "-display", "none", "-serial", "stdio", "-monitor", "none"]
        if entropy:
            cmd += ["-device", rng]
        if not clock:
            cmd += ["-rtc", "base=2000-01-01"]  # older than the system image: the guest leaves its clock unset
        self.p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        os.set_blocking(self.p.stdout.fileno(), False)
        self.log = b""
        self.wait(rb"login:", 30)
        self.cmd("root")
        self.cmd("service stop timesync")       # before it gets an address: the tests set the clock themselves
        deadline = time.time() + 20
        while b"inet 10.0.2.15" not in self.cmd("ifconfig") and time.time() < deadline:
            time.sleep(1)

    def wait(self, pattern, timeout):
        start, end = len(self.log), time.time() + timeout
        while time.time() < end:
            if select.select([self.p.stdout], [], [], 0.2)[0]:
                self.log += self.p.stdout.read() or b""
            if re.search(pattern, self.log[start:]):
                break
        return self.log[start:]

    def cmd(self, line, timeout=40):
        self.p.stdin.write(line.encode() + b"\r")
        self.p.stdin.flush()
        return self.wait(rb"\n[^\n]*[#$] $", timeout)

    def close(self):
        self.p.kill()


failed = 0


def check(what, out, expect, absent=None):
    global failed
    text = out.decode("utf-8", "replace")
    ok = expect in text and (absent is None or absent not in text)
    print("%s %s" % ("ok  " if ok else "FAIL", what))
    if not ok:
        failed += 1
        print("     expected %r in:\n     %s" % (expect, text.strip().replace("\n", "\n     ")))


def record_hellos(listener):
    """A server that reads the start of each TLS ClientHello and hangs up: bytes 11 to 43 are its random."""
    while True:
        conn, _ = listener.accept()
        with conn:
            conn.settimeout(10)
            data = b""
            while len(data) < 43:
                part = conn.recv(43 - len(data))
                if not part:
                    break
                data += part
            hellos.append(data[11:43])


def main():
    work = tempfile.mkdtemp(prefix="c3os-https-test-")
    try:
        certs = make_certs(work)
        skipped = serve(certs)
        silent = socket.create_server(("127.0.0.1", PORT + SILENT))  # never accepted: the backlog answers
        url = lambda name, path="/hello": "https://%s:%d%s" % (HOST, PORT + SERVERS[name][0], path)
        http = "http://%s:%d" % (HOST, PORT)
        disk = os.path.join(work, "disk.img")
        open(disk, "wb").truncate(64 << 20)
        now = time.strftime("%Y-%m-%d %H:%M:%S", time.gmtime())

        g = Guest(disk, clock=False)
        try:
            get = lambda u: g.cmd("wget %s -O -" % u)
            check("http still works", get(http + "/hello"), "hello from the test server")
            check("clock not set: https refused", get(url("good")), "the clock is not set")
            g.cmd('date -u -s "2020-06-01 00:00:00"')
            check("clock earlier than the system image: https refused", get(url("good")), "the clock is not set or is wrong")
            g.cmd('date -u -s "%s"' % now)
            check("test CA not installed: untrusted", get(url("good")), "not signed by a trusted authority")

            g.cmd("mkdir /etc/ssl")
            check("install the test CA bundle", g.cmd("wget %s/roots.c3ca -O /etc/ssl/roots.c3ca" % http), "saved")
            check("good certificate accepted", get(url("good")), "hello from the test server")
            check("RSA certificate accepted", get(url("rsa")), "hello from the test server")
            check("wrong host name refused", get(url("wronghost")), "not valid for this host name", "hello from")
            check("expired certificate refused", get(url("expired")), "certificate has expired", "hello from")
            check("certificate not valid yet refused", get(url("future")), "not valid yet", "hello from")
            check("self-signed certificate refused", get(url("selfsigned")), "not signed by a trusted authority", "hello from")
            check("unknown CA refused", get(url("unknownca")), "not signed by a trusted authority", "hello from")
            for name, version in (("tls12", "TLSv1.2"), ("tls13", "TLSv1.3")):
                if name in skipped:
                    print("skip %s only server (this Python cannot serve it)" % version)
                else:
                    check("%s only server" % version, get(url(name)), "hello from the test server")
            if "tls11" in skipped:
                print("skip TLS 1.1 only server (this Python cannot serve it)")
            else:
                check("TLS 1.1 only server refused", get(url("tls11")), "TLS error", "hello from")

            recorder = socket.create_server(("127.0.0.1", PORT + RECORD))
            threading.Thread(target=record_hellos, args=(recorder,), daemon=True).start()
            for _ in range(2):
                get("https://%s:%d/" % (HOST, PORT + RECORD))
            fresh = len(hellos) == 2 and len(hellos[0]) == 32 and hellos[0] != hellos[1]
            check("two runs of wget send different random bytes", b"different" if fresh else repr(hellos).encode(),
                  "different")

            start = time.time()
            out = get("https://%s:%d/" % (HOST, PORT + SILENT))
            check("silent server: handshake times out", out, "timed out")
            took = time.time() - start  # one read timeout is 15 s; closing must not wait for a second one
            verdict = "in time" if took < 25 else "took %.0f s" % took
            check("... after one read timeout, not two", verdict.encode(), "in time")

            check("chunked body", get(url("good", "/chunked")), "chunked body works")
            check("redirect http -> https", get(http + "/to-https"), "hello from the test server")
            check("relative redirect", get(url("good", "/relative")), "hello from the test server")
            check("redirect https -> http refused", get(url("good", "/to-http")), "refused a redirect from https to http", "hello from")
            check("redirect loop ends", get(url("good", "/loop")), "too many redirects")
            check("status 404 reported", get(url("good", "/missing")), "server returned status 404")
            g.cmd("wget %s -O /root/big" % url("good", "/big"), 90)
            check("512 KB download is intact", g.cmd("sha256sum /root/big", 60), hashlib.sha256(BIG).hexdigest())

            g.cmd("echo previous > /root/kept")
            g.cmd("wget %s -O /root/kept" % url("good", "/missing"))
            check("a failed status leaves the file alone", g.cmd("cat /root/kept"), "previous")
            check("cut-off body reported", g.cmd("wget %s -O /root/kept" % url("good", "/short")), "closed unexpectedly")
            check("a cut-off download leaves the file alone", g.cmd("cat /root/kept"), "previous")
            g.cmd("cd /root")
            g.cmd("wget %s" % url("good", "/hello"))
            check("saved under the name in the URL, in the current folder", g.cmd("cat /root/hello"), "hello from the test server")

            g.cmd('date -u -s "2040-01-01 00:00:00"')
            check("clock far in the future: certificate counts as expired", get(url("good")), "certificate has expired", "hello from")
            g.cmd('date -u -s "%s"' % now)
            g.cmd("chmod 666 /etc/ssl/roots.c3ca")
            check("bundle writable by others is ignored", get(url("good")), "not signed by a trusted authority", "hello from")
            g.cmd("chmod 644 /etc/ssl/roots.c3ca")
            check("bundle accepted again after chmod 644", get(url("good")), "hello from the test server")
            g.cmd("echo damaged >> /etc/ssl/roots.c3ca")
            check("damaged bundle is ignored", get(url("good")), "not signed by a trusted authority", "hello from")
        finally:
            g.close()
            open(os.path.join(BUILD, "https-test.log"), "wb").write(g.log)

        g = Guest(disk, entropy=False)
        try:
            g.cmd('date -u -s "%s"' % now)
            check("no entropy source: https refused", g.cmd("wget %s -O -" % url("good")), "no secure random numbers", "hello from")
            check("no entropy source: http still works", g.cmd("wget %s/hello -O -" % http), "hello from the test server")
        finally:
            g.close()
            open(os.path.join(BUILD, "https-test.log"), "ab").write(g.log)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    print("FAILED: %d" % failed if failed else "all passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
