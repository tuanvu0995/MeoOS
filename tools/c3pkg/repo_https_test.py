#!/usr/bin/env python3
"""Package repositories over https on QEMU, against a server on this computer: adding, installing through a
redirect, a download that breaks and is continued, a server that sends too much, a full disk, and a library that
comes with its app.

    make BUILD=build-arm64 pkg APP=hello-pkg && make -C senfs tool
    python3 tools/c3pkg/repo_https_test.py build-arm64 [output dir]

Needs the openssl command. The guest trusts a test CA put on its data disk as /etc/ssl/roots.c3ca. Uses the
certificates of tools/https-test.py, the dialog handling of repo_qemu_test.py, and one TCP port (PORT=)."""
import datetime, importlib.util, os, re, shutil, ssl, subprocess, sys, threading, time, http.server

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import repo_qemu_test as r  # noqa: E402

q, c3repo, c3sign, note, must = r.q, r.c3repo, r.c3sign, r.note, r.must
spec = importlib.util.spec_from_file_location("https_test", os.path.join(HERE, "..", "https-test.py"))
saved, sys.argv = sys.argv, sys.argv[:1]
https_test = importlib.util.module_from_spec(spec)
spec.loader.exec_module(https_test)
sys.argv = saved
PORT = int(os.environ.get("PORT", "52931"))
ADDRESS = "https://10.0.2.2:%d" % PORT


class Server(http.server.BaseHTTPRequestHandler):
    """Files of `root`, with Range; /moved/x redirects to /x; a name in `cut` is broken off halfway once."""
    protocol_version = "HTTP/1.1"
    root, cut, endless, requests = "", set(), set(), []

    def log_message(self, *a):
        pass

    def do_GET(self):
        self.requests.append((self.path, self.headers.get("Range")))
        self.close_connection = True
        if self.path.startswith("/moved/"):
            self.send_response(302)
            self.send_header("Location", self.path[len("/moved"):])
            self.send_header("Content-Length", "0")
            self.send_header("Connection", "close")
            self.end_headers()
            return
        name = self.path.lstrip("/")
        path = os.path.join(self.root, name)
        if "/" in name or not os.path.isfile(path):
            self.send_error(404)
            return
        data = open(path, "rb").read()
        if name in self.endless:
            data += bytes(len(data))
        start = 0
        m = re.match(r"bytes=(\d+)-$", self.headers.get("Range") or "")
        if m and int(m.group(1)) < len(data):
            start = int(m.group(1))
            self.send_response(206)
            self.send_header("Content-Range", "bytes %d-%d/%d" % (start, len(data) - 1, len(data)))
        else:
            self.send_response(200)
        self.send_header("Content-Length", str(len(data) - start))
        self.send_header("Connection", "close")
        self.end_headers()
        body = data[start:]
        if name in self.cut:
            self.cut.discard(name)
            body = body[:len(body) // 2]
        self.wfile.write(body)


def build_site(folder, key, signer):
    vendor = q.c3pkg.load_seed(os.path.join(q.BUILD, "keys", "pkg-test-vendor.key"))
    filler = [("res/blob.bin", os.urandom(3 << 20))]
    lib = q.c3pkg.pack({"id": "somelib", "name": "Some Library", "version": "1.0.0"},
                       [("app.deps", b"library 1\n"), ("lib/a.so", os.urandom(1 << 20))], vendor, q.PKG_ARCH)
    app = q.c3pkg.pack({"id": "uses", "name": "Uses", "version": "1.0.0"},
                       [("app.deps", b"depends somelib 1\n"), ("app.elf", sample())], signer, q.PKG_ARCH)
    files = {"tool.c3pkg": r.package("tool", "1.0.0", signer, filler), "big.c3pkg": r.package("big", "1.0.0", signer, filler),
             "long.c3pkg": r.package("long", "1.0.0", signer, filler), "uses.c3pkg": app, "somelib.c3pkg": lib}
    for name, data in files.items():
        open(os.path.join(folder, name), "wb").write(data)
    listed = c3repo.make_list(folder, key, "Web", "Test Owner", 1, r.UNTIL, [c3sign.public_key(signer).hex()])
    open(os.path.join(folder, "repo.list"), "wb").write(listed)
    open(os.path.join(folder, "repo.list.sig"), "wb").write(c3repo.sign_list(key, listed))


def sample():
    return open(os.path.join(q.BUILD, q.SAMPLE_ELF), "rb").read()


def checks(vm):
    r.administrator(vm)
    for _ in range(40):
        if "10.0.2.15" in vm.sh("ifconfig")[1]:
            break
        time.sleep(1)

    st, out = r.with_dialog(vm, "pkg repo add %s/moved" % ADDRESS, r.PASSWORD, "https-1-add")
    note(st == 0 and "added" in out, "added over https, through a redirect", out)

    st, out = vm.sh("pkg install tool; pkg list", 120)
    note(re.search(r"tool\s+1\.0\.0", out) is not None and "downloading 100%" in out, "installed over https", out)
    note(not vm.sh("ls /data/downloads")[1].strip(), "the downloaded file is gone afterwards")

    Server.cut.add("big.c3pkg")
    st, out = vm.sh("pkg install big", 120)
    left = vm.sh("ls -l /data/downloads")[1]
    note(st != 0 and "download stopped" in out and ".part" in left, "a broken download keeps what arrived", out + left)
    del Server.requests[:]
    st, out = vm.sh("pkg install big", 120)
    ranges = [rng for path, rng in Server.requests if path.endswith("big.c3pkg") and rng]
    note(st == 0 and ranges and not ranges[-1].startswith("bytes=0-"), "and the next try continues it", "%r\n%s" % (ranges, out))

    Server.endless.add("long.c3pkg")
    st, out = vm.sh("pkg install long", 120)
    note(st != 0 and "more than the list says" in out and ".part" not in vm.sh("ls /data/downloads")[1],
         "a server that sends more than listed is stopped, and nothing of it kept", out)
    Server.endless.discard("long.c3pkg")

    must(vm, "sync")
    free = int(vm.sh("df /")[1].split("\n")[1].split()[3])                 # KB
    must(vm, "dd if=/dev/zero of=/data/filler bs=64K count=%d; sync" % max(0, (free - 12 * 1024) // 64), 600)
    st, out = vm.sh("pkg install long", 120)
    note(st != 0 and re.search(r"needs \d+ MB of free disk space, \d+ MB are free", out) is not None,
         "no room: refused before the download, with the figures", out)
    must(vm, "rm /data/filler")

    st, out = vm.sh("pkg install uses; pkg list; pkg info uses", 120)
    note(re.search(r"somelib\s+1\.0\.0.*library", out) is not None and re.search(r"uses\s+1\.0\.0", out) is not None,
         "the library an app needs is downloaded and installed with it", out)


def main():
    shutil.rmtree(q.OUT, ignore_errors=True)
    os.makedirs(q.OUT)
    work = os.path.join(q.OUT, "certs")
    site = os.path.join(q.OUT, "site")
    os.makedirs(work)
    os.makedirs(site)
    https_test.make_certs(work)
    build_site(site, os.urandom(32), os.urandom(32))
    Server.root = site
    server = http.server.ThreadingHTTPServer(("127.0.0.1", PORT), Server)
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(os.path.join(work, "good.pem"), os.path.join(work, "good.key"))
    server.socket = ctx.wrap_socket(server.socket, server_side=True)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    subprocess.check_call([q.SENFS, "mkfs", q.DISK, "--create", "128M"], stdout=subprocess.DEVNULL)
    r.put("/etc/ssl/roots.c3ca", open(os.path.join(work, "roots.c3ca"), "rb").read())
    vm = q.Vm()
    vm.more = list(q.ARCH.NET_ARGS) if q.PC else ["-netdev", "user,id=n0", "-device", "virtio-net-device,netdev=n0"]
    try:
        vm.boot()
        checks(vm)
    finally:
        vm.kill()
        server.shutdown()
        shutil.rmtree(vm.dir, ignore_errors=True)
    os.unlink(q.DISK)
    print("\n%d checks, %d failed" % (len(q.results), q.results.count(False)))
    sys.exit(1 if False in q.results else 0)


if __name__ == "__main__":
    main()
