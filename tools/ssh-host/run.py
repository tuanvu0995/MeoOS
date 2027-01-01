#!/usr/bin/env python3
"""Host tests of the SSH library (lib/ssh/) against stock OpenSSH, without the OS.

  client role:  tools/ssh-host/client.c  ->  the computer's own sshd, started here on a loopback port
  server role:  the computer's own ssh   ->  tools/ssh-host/server.c
  both:         client.c -> server.c (password login, lockout)
  Rust client:  rust/c3apps/src/apps/ssh.rs on a host stand-in (rust/main.rs) -> sshd, and -> server.c

Usage: python3 tools/ssh-host/run.py [-k name-part]
Needs cc, make, rustc, and OpenSSH (sshd, ssh, ssh-keygen). Uses 127.0.0.1 ports 52200-52204 and stops every
process it started. Everything it writes goes to a temporary directory.
"""
import hashlib, os, shutil, signal, socket, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
BUILD = os.path.join(HERE, "build")
CLIENT, SERVER, RCLIENT = (os.path.join(BUILD, n) for n in ("client", "server", "rclient"))
SSHD = shutil.which("sshd") or "/usr/sbin/sshd"
P_SSHD, P_SSHD_REKEY, P_SRV, P_SRV_REKEY, P_SRV_PW = 52200, 52201, 52202, 52203, 52204
USER = os.environ.get("USER") or "user"
procs, results = [], []
only = sys.argv[sys.argv.index("-k") + 1] if "-k" in sys.argv else ""


def run(cmd, data=b"", timeout=120, env=None):
    p = subprocess.run(cmd, input=data, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=timeout, env=env)
    return p.returncode, p.stdout, p.stderr.decode(errors="replace")


def wait_port(port):
    for _ in range(100):
        try:
            socket.create_connection(("127.0.0.1", port), timeout=0.2).close()
            return
        except OSError:
            time.sleep(0.1)
    raise SystemExit("nothing listens on port %d" % port)


def start(cmd, port, log):
    p = subprocess.Popen(cmd, stdout=log, stderr=log)
    procs.append(p)
    wait_port(port)
    return p


def check(name, ok, detail=""):
    results.append((name, ok))
    print("%s  %s%s" % ("ok  " if ok else "FAIL", name, "" if ok else "   " + detail.strip()[-300:]))


def test(fn):
    if only in fn.__name__:
        try:
            fn()
        except Exception as e:           # a test that cannot run is a failed test
            check(fn.__name__, False, repr(e))
    return fn


def main():
    subprocess.check_call(["make", "-C", HERE, "-j1"], stdout=subprocess.DEVNULL)
    tmp = tempfile.mkdtemp(prefix="ssh-host-")
    T = lambda name: os.path.join(tmp, name)
    blob = os.urandom(3 * 1024 * 1024 + 17)
    digest = hashlib.sha256(blob).hexdigest()

    # keys: one made by OpenSSH, one made by the library, one that nobody trusts, one with a passphrase
    run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", T("host_key")])
    run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-C", "made by openssh", "-f", T("id_openssh")])
    run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", T("id_stranger")])
    run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "secret", "-f", T("id_locked")])
    rc, lib_key, _ = run([CLIENT, "-G", T("id_lib")])
    os.chmod(T("id_lib"), 0o600)
    with open(T("authorized_keys"), "w") as f:
        f.write("# test keys\n" + open(T("id_openssh.pub")).read() + open(T("id_lib.pub")).read())
    cfg = ["ListenAddress 127.0.0.1", "HostKey " + T("host_key"), "AuthorizedKeysFile " + T("authorized_keys"),
           "StrictModes no", "UsePAM no", "PasswordAuthentication no", "KbdInteractiveAuthentication no",
           "LogLevel VERBOSE"]
    for name, port, extra in (("sshd", P_SSHD, []), ("sshd_rekey", P_SSHD_REKEY, ["RekeyLimit 256K"])):
        with open(T(name + ".conf"), "w") as f:
            f.write("\n".join(cfg + ["Port %d" % port, "PidFile " + T(name + ".pid")] + extra) + "\n")
        start([SSHD, "-D", "-e", "-f", T(name + ".conf")], port, open(T(name + ".log"), "w"))
    srv_log = open(T("server.log"), "w")
    start([SERVER, "-p", str(P_SRV), "-a", T("authorized_keys"), "-o", T("kh_srv")], P_SRV, srv_log)
    start([SERVER, "-p", str(P_SRV_REKEY), "-a", T("authorized_keys"), "-o", T("kh_srv_rekey"), "-r"], P_SRV_REKEY, srv_log)
    start([SERVER, "-p", str(P_SRV_PW), "-a", T("authorized_keys"), "-o", T("kh_srv_pw"), "-P", "right horse", "-d", "200"],
          P_SRV_PW, srv_log)

    def client(args, command, data=b"", port=P_SSHD, kh="kh_client", user=USER):
        return run([CLIENT, "-v", "-p", str(port), "-k", T(kh)] + args + ["%s@127.0.0.1" % user, command], data)

    def ssh(args, command, data=b"", port=P_SRV, kh="kh_srv", key="id_openssh"):
        cmd = ["ssh", "-F", "none", "-p", str(port), "-i", T(key), "-o", "IdentitiesOnly=yes", "-o", "IdentityAgent=none",
               "-o", "UserKnownHostsFile=" + T(kh), "-o", "StrictHostKeyChecking=yes", "-o", "BatchMode=yes",
               "-o", "PreferredAuthentications=publickey"] + args + ["dev@127.0.0.1"] + ([command] if command else [])
        return run(cmd, data)

    # ---- key formats ----
    @test
    def keys_library_key_read_by_openssh():
        rc, out, err = run(["ssh-keygen", "-y", "-f", T("id_lib")])
        check("a key file written by the library is read by ssh-keygen", rc == 0 and out.split()[1] == open(T("id_lib.pub")).read().split()[1].encode(), err)
        rc, out, err = run(["ssh-keygen", "-l", "-f", T("id_lib.pub")])
        check("fingerprint equals ssh-keygen -l", rc == 0 and out.split()[1] == lib_key.split()[0], out.decode() + lib_key.decode())

    @test
    def keys_openssh_key_read_by_library():
        rc, out, err = run([CLIENT, "-F", T("id_openssh")])
        check("a key file written by OpenSSH is read by the library", rc == 0 and out.split()[2] == open(T("id_openssh.pub")).read().split()[1].encode(), err)
        rc, out, err = run([CLIENT, "-F", T("id_locked")])
        check("a passphrase-protected key is reported as encrypted", rc == 1 and "encrypted" in err, err)
        rc, out, err = run([CLIENT, "-F", T("host_key.pub")])
        check("a file that is not a private key is refused", rc == 1 and "bad" in err, err)

    # ---- client role against stock sshd ----
    @test
    def client_host_key_first_use_and_change():
        rc, out, err = client(["-i", T("id_lib")], "echo hello")
        check("unknown host is refused when nobody accepts it", rc == 3 and "unknown" in err, err)
        rc, out, err = client(["-i", T("id_lib"), "-a"], "echo hello")
        check("first use: key stored, key login, command output", rc == 0 and out == b"hello\n" and "added" in err, err)
        rc2, out2, _ = run(["ssh-keygen", "-F", "[127.0.0.1]:%d" % P_SSHD, "-f", T("kh_client")])
        check("OpenSSH finds the host in the known_hosts line the library wrote", rc2 == 0 and b"ssh-ed25519" in out2)
        rc, out, err = client(["-i", T("id_lib")], "echo again")
        check("known host: accepted without asking", rc == 0 and out == b"again\n" and "added" not in err, err)
        other = open(T("id_stranger.pub")).read().split()[1]
        with open(T("kh_changed"), "w") as f:
            f.write("[127.0.0.1]:%d ssh-ed25519 %s\n" % (P_SSHD, other))
        rc, out, err = client(["-i", T("id_lib"), "-a"], "echo never", kh="kh_changed")
        check("changed host key: refused, also with accept-new", rc == 3 and "CHANGED" in err and out == b"", err)
        log = open(T("sshd.log")).read()
        check("no login was attempted with the changed key", "never" not in log)

    @test
    def client_login():
        rc, out, err = client(["-i", T("id_openssh")], "echo $USER")
        check("login with a key made by OpenSSH", rc == 0 and out.strip() == USER.encode(), err)
        rc, out, err = client(["-i", T("id_stranger")], "echo no")
        check("a key the server does not know is refused", rc == 254 and out == b"", err)
        rc, out, err = client([], "echo no")
        check("no key and no password: refused, methods listed", rc == 254 and "methods publickey" in err, err)

    @test
    def client_exit_status_and_stderr():
        rc, out, err = client(["-i", T("id_lib")], "echo out; echo err >&2; exit 7")
        check("exit status and separate stderr", rc == 7 and out == b"out\n" and "err\n" in err, err)
        rc, out, err = client(["-i", T("id_lib")], "kill -9 $$")
        check("a command ended by a signal gives 255", rc == 255, err)

    @test
    def client_binary_both_ways():
        rc, out, err = client(["-i", T("id_lib")], "cat", blob)
        check("3 MB through 'cat' comes back identical", rc == 0 and hashlib.sha256(out).hexdigest() == digest, err + " got %d bytes" % len(out))
        rc, out, err = client(["-i", T("id_lib")], "wc -c", blob)
        check("upload ends with EOF and is complete", rc == 0 and int(out.strip() or 0) == len(blob), err)

    @test
    def client_pty():
        rc, out, err = client(["-i", T("id_lib"), "-t", "97,31"], "stty size; tty >/dev/null && echo is-a-tty")
        check("pty request carries the window size", rc == 0 and b"31 97" in out and b"is-a-tty" in out, err + out.decode(errors="replace"))

    @test
    def client_rekey():
        rc, out, err = client(["-i", T("id_lib"), "-R", "262144"], "cat", blob)
        n = int(err.split("rekeys ")[1].split()[0]) if "rekeys " in err else -1
        check("re-keying started by the library client (every 256 KB), data intact", rc == 0 and n >= 5 and hashlib.sha256(out).hexdigest() == digest, err)
        rc, out, err = client(["-i", T("id_lib"), "-a"], "cat", blob, port=P_SSHD_REKEY, kh="kh_client2")
        n = int(err.split("rekeys ")[1].split()[0]) if "rekeys " in err else -1
        check("re-keying started by sshd (RekeyLimit 256K), data intact", rc == 0 and n >= 5 and hashlib.sha256(out).hexdigest() == digest, err)

    # ---- server role against the stock ssh client ----
    @test
    def server_login_and_requests():
        rc, out, err = ssh([], "exit 9")
        check("ssh client: key login, exit status, stderr", rc == 9 and "bye" in err, err)
        rc, out, err = ssh([], "cat", key="id_stranger")
        check("ssh client: unknown key refused", rc == 255 and "Permission denied (publickey)" in err, err)
        rc, out, err = ssh([], "uname -a")
        check("ssh client: a command that is not registered is refused", rc != 0 and out == b"", err)
        rc, out, err = ssh(["-tt"], "")
        check("ssh client: pty and shell are refused", rc != 0 and ("PTY allocation request failed" in err or "shell request failed" in err), err)
        rc, out, err = ssh(["-s"], "meo-dev", b"ping\n")
        check("ssh client: subsystem meo-dev echoes", rc == 0 and out == b"ping\n", err)
        rc, out, err = ssh(["-s"], "sftp", b"")
        check("ssh client: another subsystem is refused", rc != 0, err)

    @test
    def server_binary_both_ways():
        rc, out, err = ssh([], "cat", blob)
        check("ssh client: 3 MB through the library server comes back identical", rc == 0 and hashlib.sha256(out).hexdigest() == digest, err + " got %d bytes" % len(out))
        rc, out, err = ssh([], "sink", blob)
        check("ssh client: upload counted completely", rc == 0 and int(out.strip() or 0) == len(blob), err)

    @test
    def server_two_channels():
        sock = T("mux")
        rc, out, err = ssh(["-M", "-S", sock, "-N", "-f"], "")
        check("ssh client: master connection", rc == 0, err)
        base = ["ssh", "-F", "none", "-S", sock, "-p", str(P_SRV), "dev@127.0.0.1"]
        a = subprocess.Popen(base + ["gen 4000000"], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        b = subprocess.Popen(base + ["gen 4000000"], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        c = subprocess.run(base + ["cat"], input=blob, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=120)
        oa, ob = a.communicate(timeout=120)[0], b.communicate(timeout=120)[0]
        check("three channels at once on one connection, each complete",
              len(oa) == 4000000 and len(ob) == 4000000 and hashlib.sha256(c.stdout).hexdigest() == digest and a.returncode == 0 and b.returncode == 0,
              "%d %d %d" % (len(oa), len(ob), len(c.stdout)))
        quiet = dict(stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        four = [subprocess.Popen(base + ["gen 60000000"], **quiet) for _ in range(4)]
        time.sleep(0.5)
        fifth = subprocess.Popen(base + ["gen 10"], **quiet)
        try:                                # a refused multiplexed ssh prints the refusal but does not always exit
            err = fifth.communicate(timeout=3)[1]
        except subprocess.TimeoutExpired:
            fifth.kill()
            err = fifth.communicate()[1]
        check("a fifth channel is refused while four are open", b"refused" in err, err.decode(errors="replace"))
        check("the four open channels are not disturbed by it", all(p.wait(timeout=120) == 0 for p in four))
        run(["ssh", "-F", "none", "-S", sock, "-O", "exit", "-p", str(P_SRV), "dev@127.0.0.1"])

    @test
    def server_rekey():
        rc, out, err = ssh(["-o", "RekeyLimit=256K"], "cat", blob, port=P_SRV_REKEY, kh="kh_srv_rekey")
        check("ssh client re-keys every 256 KB against the library server, data intact", rc == 0 and hashlib.sha256(out).hexdigest() == digest, err)
        time.sleep(0.3)
        srv_log.flush()
        log = open(T("server.log")).read()
        n = max([int(l.split("rekeys ")[1]) for l in log.splitlines() if "rekeys " in l] or [0])
        check("the server counted the key exchanges", n >= 5, "rekeys %d" % n)
        rc, out, err = ssh(["-o", "RekeyLimit=256K"], "cat", blob[:600000])
        check("with re-keying off the server ends the connection instead", rc == 255 and len(out) < 600000, err)

    # ---- the Rust client (the OS's ssh and ssh-keygen) on a host stand-in for the system ----
    def rust(args, data=b"", home="rhome", **env):
        e = dict(os.environ, HOME=T(home), **env)
        os.makedirs(T(home), mode=0o755, exist_ok=True)
        rc, out, err = run([RCLIENT] + args, data, env=e)
        return rc, out.decode(errors="replace"), out

    def rssh(command, data=b"", port=P_SSHD, home="rhome", opts=(), **env):
        return rust(["ssh", "-p", str(port), *opts, "127.0.0.1"] + ([command] if command else []), data, home, **env)

    @test
    def rust_keygen():
        check("the Rust binding's structures match sdk/include/ssh.h", run([RCLIENT, "layout"])[0] == 0)
        rc, out, _ = run([sys.executable, os.path.join(HERE, "check-binding.py")])
        check("the Rust binding's functions and constants match sdk/include/ssh.h", rc == 0, out.decode())
        rc, text, _ = rust(["ssh-keygen"])
        key = T("rhome/.ssh/id_ed25519")
        check("ssh-keygen: key pair, fingerprint shown", rc == 0 and "Fingerprint: SHA256:" in text and os.path.exists(key), text)
        check("ssh-keygen: ~/.ssh is 0700, the private key 0600, the public key 0644",
              [os.stat(T("rhome/.ssh")).st_mode & 0o777, os.stat(key).st_mode & 0o777, os.stat(key + ".pub").st_mode & 0o777] == [0o700, 0o600, 0o644])
        rc2, out, err = run(["ssh-keygen", "-y", "-f", key])
        check("ssh-keygen: OpenSSH reads the key and derives the same public key", rc2 == 0 and out.split()[1] == open(key + ".pub").read().split()[1].encode(), err)
        rc, text, _ = rust(["ssh-keygen"])
        check("ssh-keygen: an existing key is not replaced", rc == 1 and "exists already" in text, text)
        with open(T("authorized_keys"), "a") as f:
            f.write(open(key + ".pub").read())
        check("usage error", rust(["ssh"])[0] == 2 and rust(["ssh", "-p", "0", "x"])[0] == 2)

    @test
    def rust_host_key():
        fp = run(["ssh-keygen", "-l", "-f", T("host_key.pub")])[1].split()[1].decode()
        kh = T("rhome/.ssh/known_hosts")
        rc, text, _ = rssh("echo hello", b"no\n")
        check("unknown host: fingerprint and question; no: not connected, nothing stored", rc == 255 and fp in text and "yes or no" in text and "Not connected" in text and not os.path.exists(kh), text)
        rc, text, _ = rssh("echo hello", b"y\n")
        check("only the word yes is a yes", rc == 255 and "Not connected" in text and not os.path.exists(kh), text)
        rc, text, _ = rssh("echo hello", b"yes\n", SSH_TEST_BACKGROUND="1")
        check("nobody to ask: an unknown host is refused", rc == 255 and "Not connected" in text and "yes or no" not in text, text)
        rc, text, _ = rssh("echo hello", b"yes\n")
        check("yes: key stored (0600), key login, command output", rc == 0 and "Stored the key" in text and text.endswith("hello\n") and os.stat(kh).st_mode & 0o777 == 0o600, text)
        rc, text, _ = rssh("echo again; exit 7")
        check("known host: no question; exit status", rc == 7 and text == "again\n", text)
        os.makedirs(T("rhome2/.ssh"), mode=0o700)
        shutil.copy(T("rhome/.ssh/id_ed25519"), T("rhome2/.ssh/id_ed25519"))
        with open(T("rhome2/.ssh/known_hosts"), "w") as f:
            f.write("[127.0.0.1]:%d ssh-ed25519 %s\n" % (P_SSHD, open(T("id_stranger.pub")).read().split()[1]))
        rc, text, _ = rssh("echo never", b"yes\n", home="rhome2")
        check("changed host key: loud warning, no connection, no way on", rc == 255 and "HOST IDENTIFICATION HAS CHANGED" in text and "never" not in text.replace("never\n", "X") and "yes or no" not in text, text)
        os.chmod(kh, 0o666)
        rc, text, _ = rssh("echo no")
        check("known_hosts writable by others: the client stops", rc == 255 and "cannot be trusted" in text and "no\n" not in text, text)
        os.chmod(kh, 0o600)

    @test
    def rust_login():
        key = T("rhome/.ssh/id_ed25519")
        os.chmod(key, 0o644)
        rc, text, _ = rssh("echo no")
        check("a private key readable by others is not used", rc == 255 and "bad owner or mode" in text and "Permission denied (publickey" in text, text)
        os.chmod(key, 0o600)
        rc, text, _ = rssh("echo no", opts=["-i", T("id_locked")])
        check("a passphrase-protected key is reported and not used", rc == 255 and "passphrase" in text, text)
        rc, text, _ = rssh("echo yes", opts=["-i", T("id_openssh")])
        check("-i with a key made by OpenSSH", rc == 0 and text == "yes\n", text)
        rc, text, _ = rust(["ssh", "-p", str(P_SSHD + 90), "127.0.0.1", "true"])
        check("nothing listens: message, status 255", rc == 255 and "cannot connect" in text, text)
        # password, against the library's own server (this computer's sshd would need a real account password)
        rc, text, _ = rust(["ssh", "-p", str(P_SRV_PW), "dev@127.0.0.1", "exit 4"], b"yes\nwrong\nright horse\n", "rhome3")
        check("password login: asked again after a wrong one, then in", rc == 4 and "dev@127.0.0.1's password:" in text and "please try again" in text, text)
        rc, text, _ = rust(["ssh", "-p", str(P_SRV_PW), "dev@127.0.0.1", "exit 4"], b"right horse\n", "rhome3", SSH_TEST_BACKGROUND="1")
        check("nobody to ask: no password prompt", rc == 255 and "password:" not in text and "Permission denied" in text, text)

    @test
    def rust_data():
        rc, _, raw = rssh("cat", blob)
        check("Rust client: 3 MB through 'cat' comes back identical", rc == 0 and hashlib.sha256(raw).hexdigest() == digest, "got %d bytes" % len(raw))
        rc, text, _ = rssh("wc -c", blob)
        check("Rust client: upload ends with EOF and is complete", rc == 0 and int(text.strip() or 0) == len(blob), text)
        rc, _, raw = rssh("cat", blob, SSH_TEST_REKEY="262144")
        check("Rust client: re-keying every 256 KB, data intact", rc == 0 and hashlib.sha256(raw).hexdigest() == digest, "got %d bytes" % len(raw))
        rc, _, raw = rssh("cat", b"yes\n" + blob, port=P_SSHD_REKEY)
        check("Rust client: re-keying started by sshd, data intact", rc == 0 and hashlib.sha256(raw[-len(blob):]).hexdigest() == digest, "got %d bytes" % len(raw))

    @test
    def rust_terminal():
        rc, text, _ = rssh("stty size; tty >/dev/null && echo is-a-tty", opts=["-t"], SSH_TEST_SIZE="97,31")
        check("Rust client: -t gives a pty of the window's size", rc == 0 and "31 97" in text and "is-a-tty" in text and "Connection to 127.0.0.1 closed." in text, text)
        rc, text, _ = rssh("tty", opts=["-T"])
        check("Rust client: a command gets no pty by default", "not a tty" in text, text)
        rc, text, _ = rssh("", b"echo rs-$((6*7))\nexit 5\n")
        check("Rust client: login session, keys pass through, exit status, 'Connection closed'", rc == 5 and "rs-42" in text and "Connection to 127.0.0.1 closed." in text, text[-300:])
        t0 = time.time()
        rc, text, _ = rssh("", b"sleep 30\n\n~.")
        check("Rust client: Enter ~ . leaves a session at once", rc == 255 and time.time() - t0 < 10 and "Connection to 127.0.0.1 closed." in text, text[-300:])
        # (Enter ~ ~ leaves one ~ on the line; Ctrl-U drops it again)
        rc, text, _ = rssh("", b"echo 'a~b ~~ x'\n\n~~\x15echo tilde-$((6*7))\nexit\n")
        check("Rust client: ~ inside a line and Enter ~ ~ are passed on", rc == 0 and "a~b ~~ x" in text and "tilde-42" in text, text[-300:])

    # ---- library client against library server: password login and lockout ----
    @test
    def both_password_and_lockout():
        rc, out, err = client(["-a", "-P", "right horse"], "exit 4", port=P_SRV_PW, kh="kh_pw", user="dev")
        check("password login", rc == 4 and "methods publickey,password" in err, err)
        rc, out, err = client(["-P", "right horse"], "exit 4", port=P_SRV_PW, kh="kh_pw", user="Bad/Name")
        check("a name that cannot be an account still gets a normal answer", rc == 4 or rc == 254, err)
        t0 = time.time()
        rc, out, err = client(["-P", "wrong"], "exit 4", port=P_SRV_PW, kh="kh_pw", user="dev")
        check("wrong password refused, not sooner than the delay", rc == 254 and time.time() - t0 >= 0.2, err)
        for _ in range(4):
            rc, out, err = client(["-P", "wrong"], "exit 4", port=P_SRV_PW, kh="kh_pw", user="dev")
        check("the fifth failure ends the connection", rc == 255, err)
        rc, out, err = client(["-P", "right horse"], "exit 4", port=P_SRV_PW, kh="kh_pw", user="dev")
        check("the address is locked out afterwards, also with the right password", rc == 255, err)

    for p in procs:
        p.send_signal(signal.SIGTERM)
    for p in procs:
        try:
            p.wait(timeout=5)
        except subprocess.TimeoutExpired:
            p.kill()
    failed = [n for n, ok in results if not ok]
    print("\n%d checks, %d failed" % (len(results), len(failed)))
    if failed:
        print("logs kept in " + tmp)
    else:
        shutil.rmtree(tmp, ignore_errors=True)
    return 1 if failed else 0


if __name__ == "__main__":
    try:
        code = main()
    finally:
        for p in procs:
            if p.poll() is None:
                p.kill()
    sys.exit(code)
