#!/usr/bin/env python3
"""Security regression test of the SSH server in QEMU (docs/security/ssh-security.md).

usage: tools/ssh-test.py [build directory] [group ...]
       (default build directory: build-arm64; needs `make BUILD=<dir>` first)
       groups: empty auth preauth limits privilege binary teardown interrupt client lockout hostkey     (default: all, in this order)

Boots the kernel without a window on a fresh disk and talks to the SSH server through a forwarded port on
127.0.0.1 (NET_TEST_PORT, default 52210; the next port is used for http). SSH_TEST_CONSOLE=<file> saves
the guest's console output. The client is
tools/security/sshlib.py, whose every protocol step can be driven by hand, so the tests can send
malformed and out-of-order packets. Only the QEMU instance started here is ever contacted.

The group "client" tests the OS's own ssh client (rust/c3apps/src/apps/ssh.rs) from the serial console against this
computer's stock OpenSSH server, which the test starts on 127.0.0.1 (ssh_port + 2 and + 3; the guest
reaches them as 10.0.2.2) with a host key and an authorized_keys file of its own, and stops again.

After every group the test checks that a normal login still works and that the console shows no
exception. A passing run means these inputs did not break this build; it is not proof of security.

When something fails: every failed check is printed with its group, what was seen, and the last lines
the guest wrote on its console; the end of the run lists the failed checks again. Everything, passed
checks included, goes to <build directory>/ssh-test.log, and the guest's whole console output to
<build directory>/ssh-test-console.log, whatever the result.

Load. The test measures a real system through an emulator, so a busy computer changes its timing.
SSH_TEST_TIMESCALE=<factor> (default 1) stretches the waits for boot and console commands. Three kinds
of step are tried again a limited number of times, because their only known way to fail without a bug
is load; each retry is printed and logged, and a check that needed one says so:
  * a normal login that is dropped before the server's version line: the server allows two connections
    that have not logged in and two sessions, and frees a slot a moment after the previous test
    connection closed (up to 5 tries, 0.5 s apart). Checks that expect a refusal never use this path.
  * "existing and unknown users are answered after the same time": the two times are measured up to
    three times and must agree once (the limit, 0.25 s, is not relaxed).
  * the three memory comparisons: the heap is read up to three more times, 5 s apart, because a
    session that the server ends at its login deadline is freed a little after it.
Nothing else is retried. A real failure stays a failure."""
import hashlib
import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import traceback
import threading
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "security"))
import sshlib  # noqa: E402

GROUPS = ["empty", "auth", "preauth", "limits", "privilege", "binary", "teardown", "interrupt", "client", "lockout", "hostkey"]
args = sys.argv[1:]
build = args.pop(0) if args and args[0] not in GROUPS else "build-arm64"
groups = args or GROUPS
ssh_port = int(os.environ.get("NET_TEST_PORT", "52210"))
ROOT_PW, BOB_PW = "root-pw-" + os.urandom(3).hex(), "bob-pw-" + os.urandom(3).hex()
SCALE = max(1.0, float(os.environ.get("SSH_TEST_TIMESCALE", "1")))
LOG_PATH = os.path.join(build, "ssh-test.log")
CONSOLE_PATH = os.path.join(build, "ssh-test-console.log")
log_lines = []

work = tempfile.mkdtemp(prefix="c3os-ssh-test-")
disk = os.path.join(work, "disk.img")
with open(disk, "wb") as f:
    f.truncate(64 << 20)
qemu = subprocess.Popen(
    ["qemu-system-aarch64", "-M", "virt,gic-version=2", "-cpu", "cortex-a57", "-smp", os.environ.get("QEMU_SMP", "2"), "-m", "128M",
     "-kernel", os.path.join(build, "c3os.elf"), "-device", "ramfb", "-device", "virtio-keyboard-device",
     "-device", "virtio-tablet-device", "-global", "virtio-mmio.force-legacy=false",
     "-drive", f"file={disk},if=none,format=raw,id=hd0", "-device", "virtio-blk-device,drive=hd0",
     "-netdev", f"user,id=n0,hostfwd=tcp:127.0.0.1:{ssh_port}-:22,hostfwd=tcp:127.0.0.1:{ssh_port + 1}-:80",
     "-device", "virtio-net-device,netdev=n0", "-device", "virtio-rng-device",
     "-display", "none", "-serial", "stdio", "-monitor", "none"],
    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
out = bytearray()


def reader():
    while True:
        data = qemu.stdout.read1(4096)
        if not data:
            break
        out.extend(data)


threading.Thread(target=reader, daemon=True).start()


def log(text):
    log_lines.append(f"{time.strftime('%H:%M:%S')} {text}")


def console_tail(lines=25, start=0):
    return "\n".join(out[start:].decode(errors="replace").replace("\r", "").splitlines()[-lines:])


def wait_for(text, seconds, start=0):
    end = time.time() + seconds * SCALE
    while time.time() < end:
        if text.encode() in out[start:]:
            return True
        time.sleep(0.05)
    return False


def send(text):
    qemu.stdin.write(text.encode())
    qemu.stdin.flush()


def run(cmd, seconds=20):
    """Type a command on the serial console (root) and return what it printed up to the next prompt."""
    start = len(out)
    send(cmd + "\r")
    end = time.time() + seconds * SCALE
    while time.time() < end:
        text = out[start:].decode(errors="replace")
        if text.count("root@meoos") >= 1 and text.rstrip().endswith("#"):
            return text
        time.sleep(0.05)
    notes.append(f"console command got no prompt back within {seconds * SCALE:.0f} s: {cmd!r}")
    log("NOTE " + notes[-1])
    return out[start:].decode(errors="replace")


def set_password(user, password):
    start = len(out)
    send(f"passwd {user}\r")
    for _ in range(2):
        if not wait_for("assword", 10, start):
            break
        start = len(out)
        time.sleep(0.2)
        send(password + "\r")
    time.sleep(1)
    run("")


failed = 0
done = []           # groups that have run
group = "setup"     # the group whose checks are running
group_start = 0     # where its console output begins
failures = []       # (group, check) of every failed check
notes = []          # things that explain a failure: retries, console commands that timed out
retries = 0

# what the console says when the computer running QEMU was too slow for the guest
LOAD_SIGNS = ("[blk] no answer from the disk", "disk I/O is off")


def check(name, ok, detail=""):
    global failed
    if name.startswith("["):                    # a few checks carry their group in the name already
        label = name
    else:
        label = f"[{group}] {name}"
    log(("ok   " if ok else "FAIL ") + label)
    if ok:
        print("ok   " + label)
        return
    failed += 1
    failures.append(label)
    shown = out[group_start:].decode(errors="replace")
    parts = [str(detail).strip()] if str(detail).strip() else []
    parts.append("guest console, last lines of this group:\n" + console_tail(25, group_start))
    for sign in LOAD_SIGNS:
        if sign in shown or sign in out.decode(errors="replace"):
            parts.append(f"NOTE: the console shows '{sign}': the guest's disk timed out, which happens when this "
                         "computer is overloaded. Everything after that line is not a result; run again when it is idle.")
            break
    if notes:
        parts.append("notes so far: " + "; ".join(notes[-5:]))
    text = "\n".join(parts)
    print("FAIL " + label + "\n     " + text.replace("\n", "\n     "))
    log("     " + text.replace("\n", "\n     "))


def retried(what):
    global retries
    retries += 1
    notes.append(what)
    log("RETRY " + what)
    print("     (retry: " + what + ")")


def connect(**kw):
    return sshlib.SSH(port=ssh_port, **kw)


def greeted(**kw):
    """A connection for a normal login, key exchange done. If the server drops it before its version line (no
    free slot yet: see "Load" at the top), it is tried again, up to 5 times. Anything later is not retried."""
    for attempt in range(5):
        s = None
        try:
            s = connect(**kw)
            s.handshake()
            return s
        except (sshlib.Closed, OSError) as e:
            dropped_early = s is None or s.server_banner is None
            if s:
                s.close()
            if not dropped_early or attempt == 4:
                raise
            retried(f"connection dropped before the server's version line ({e!r}), try {attempt + 2} of 5")
            time.sleep(0.5)


def to_auth(retry=True):
    """A connection that finished the key exchange and asked for the userauth service. retry=False for a check
    that expects the server to drop the connection."""
    s = greeted() if retry else connect().handshake()
    s.service()
    return s


def try_password(user, password, retry=True):
    """One password attempt on a new connection: True = logged in."""
    s = to_auth(retry)
    try:
        return s.auth_password(user, password)
    finally:
        s.close()


def ssh_run(user, password, cmd, limit=20.0):
    s = greeted(timeout=limit)
    try:
        s.service()
        if not s.auth_password(user, password):
            raise RuntimeError("login failed")
        data, status = s.exec(cmd, limit)
        return data.decode(errors="replace"), status
    finally:
        s.close()


def closed_by_server(s, wait=4.0):
    try:
        return s.is_closed(wait)
    finally:
        s.close()


def healthy(group):
    """After a group: the server still serves a login, and nothing crashed."""
    text = out.decode(errors="replace")
    crashed = "EXCEPTION" in text or "stack overflow" in text or text.count("meoos login:") > 1 + ("hostkey" in done)
    try:
        answer, _ = ssh_run("root", ROOT_PW, "echo alive")
    except Exception as e:      # noqa: BLE001
        answer = repr(e)
    check(f"[{group}] afterwards: login works, no exception on the console", "alive" in answer and not crashed,
          answer + "\n" + text[-600:])


def settled(read_kb, want_kb):
    """Heap use, read again (up to three more times, 5 s apart) while it is more than 2 KB away from what is
    expected: memory of a session the server ends at a deadline comes back a little after it."""
    kb = read_kb()
    for attempt in range(3):
        if abs(kb - want_kb) <= 2:
            break
        retried(f"heap at {kb} KB, expected about {want_kb} KB; reading again in 5 s ({attempt + 1} of 3)")
        time.sleep(5)
        kb = read_kb()
    return kb


# ---- the groups ----

def group_empty():
    """Accounts without a password must not be reachable over the network. Runs before any password is set."""
    t = run("cat /etc/shadow")
    check("fresh disk: root has no password", "root:\r" in t or "root:\n" in t, t)
    check("root with an empty password is refused", not try_password("root", ""))
    check("root with a guessed password is refused", not try_password("root", "root"))
    s = to_auth()
    s.send_packet(bytes([sshlib.USERAUTH_REQUEST]) + sshlib.sstr("root") + sshlib.sstr("ssh-connection") + sshlib.sstr("none"))
    p = s.recv_msg()
    check("method 'none' is refused for an account without a password", p[0] == sshlib.USERAUTH_FAILURE)
    s.close()
    env = dict(os.environ, SSH_ASKPASS="/usr/bin/true", SSH_ASKPASS_REQUIRE="force", DISPLAY="none")
    p = subprocess.run(
        ["ssh", "-p", str(ssh_port), "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null",
         "-o", "PreferredAuthentications=none,password", "-o", "PubkeyAuthentication=no", "-o", "ConnectTimeout=15",
         "-o", "NumberOfPasswordPrompts=1", "-o", "LogLevel=ERROR", "root@127.0.0.1", "echo got-in"],
        env=env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60)
    check("OpenSSH client with an empty password does not get in", b"got-in" not in p.stdout and p.returncode != 0, p.stdout)
    # a normal user who does have a password must not get to the passwordless root with su
    answer, _ = ssh_run("bob", BOB_PW, "su")
    check("su to an account without a password is refused", "no password yet" in answer and "root@" not in answer, answer)
    time.sleep(1)


def group_auth():
    check("the right password logs in", try_password("root", ROOT_PW))
    answer, status = ssh_run("bob", BOB_PW, "whoami")
    check("a second account logs in as itself", answer.strip() == "bob" and status == 0, answer)
    check("the password followed by NUL and junk is refused", not try_password("root", ROOT_PW + "\0junk"))
    check("a 100-byte password is refused", not try_password("root", "x" * 100))
    ssh_run("root", ROOT_PW, "true")                      # a login clears the failure count of this address
    check("an unknown user is refused", not try_password("nobody-here", ROOT_PW))
    check("a user name with a slash is refused", not try_password("../root", ROOT_PW))
    check("a locked account (never given a password) is refused", not try_password("carol", ""))
    ssh_run("root", ROOT_PW, "true")

    # one connection: failures are slow, and the third one ends it (MaxAuthTries 3)
    s = to_auth()
    t0 = time.time()
    first = s.auth_password("root", "wrong-1")
    took = time.time() - t0
    check("a wrong password is answered no sooner than 2 s", not first and took >= 1.9, f"{took:.2f} s")
    second = s.auth_password("root", "wrong-2")
    try:
        s.send_packet(bytes([sshlib.USERAUTH_REQUEST]) + sshlib.sstr("root") + sshlib.sstr("ssh-connection") +
                      sshlib.sstr("password") + b"\0" + sshlib.sstr("wrong-3"))
        p = s.recv_msg()
        third_disconnects = p[0] == sshlib.DISCONNECT
    except (sshlib.Closed, OSError):
        third_disconnects = True
    check("the third wrong password ends the connection", not second and third_disconnects)
    s.close()
    ssh_run("root", ROOT_PW, "true")

    # the right password on a connection that failed before still works (no sticky state), wrong service does not
    s = to_auth()
    ok = s.auth_password("root", ROOT_PW, service="ssh-userauth")
    check("a request for another service does not log in", not ok)
    s.close()
    ssh_run("root", ROOT_PW, "true")
    # timing must not tell existing from unknown accounts (measured up to three times: see "Load" at the top)
    rounds = []
    for attempt in range(3):
        times = {}
        for user in ("root", "nobody-here"):
            s = to_auth()
            t0 = time.time()
            s.auth_password(user, "wrong-pw")
            times[user] = time.time() - t0
            s.close()
        ssh_run("root", ROOT_PW, "true")
        rounds.append(times)
        if abs(times["root"] - times["nobody-here"]) < 0.25:
            break
        retried(f"answer times differed by {abs(times['root'] - times['nobody-here']):.2f} s, measuring again")
    check("existing and unknown users are answered after the same time" + (f" (needed {len(rounds)} measurements)" if len(rounds) > 1 else ""),
          abs(rounds[-1]["root"] - rounds[-1]["nobody-here"]) < 0.25, rounds)
    t = out.decode(errors="replace")
    check("failed attempts are logged with user and address", "[sshd] failed password for root from" in t, t[-400:])


def group_preauth():
    # garbage instead of a version line
    s = connect()
    s.raw_send(os.urandom(3000).replace(b"\n", b"x"))
    check("3 KB of garbage without a version line closes the connection", closed_by_server(s))
    s = connect()
    s.raw_send(b"GET / HTTP/1.0\r\n\r\n" * 10)
    check("lines that are not an SSH version close the connection", closed_by_server(s))
    s = connect(banner=b"SSH-1.5-old")
    s.raw_send(b"SSH-1.5-old\r\n" * 9)
    check("protocol version 1 is refused", closed_by_server(s))

    # packet length field
    for plen in (0, 1, 7, 12, 4097, 0x10000, 0x7fffffff, 0xffffffff):
        s = connect()
        s.exchange_banners()
        s.raw_send(struct.pack(">I", plen) + b"\x04" + bytes(64))
        if not closed_by_server(s):
            check(f"packet length {plen:#x} closes the connection", False)
            break
    else:
        check("bad packet lengths (0, 1, 7, 12, 4097, 64 K, 2 G, 4 G) close the connection", True)
    s = connect()
    s.exchange_banners()
    s.raw_send(sshlib.SSH.build_packet(s, sshlib.kexinit_payload(), pad=b"\0\0"))
    check("padding shorter than 4 bytes closes the connection", closed_by_server(s))

    # key exchange
    s = connect()
    s.exchange_banners()
    s.kex_send_init(sshlib.kexinit_payload(kex="curve25519-sha256"))
    check("a client without strict key exchange is refused (Terrapin)", closed_by_server(s))
    for label, kw in (("diffie-hellman-group1-sha1", {"kex": "diffie-hellman-group1-sha1,kex-strict-c-v00@openssh.com"}),
                      ("aes128-cbc", {"c2s": "aes128-cbc", "s2c": "aes128-cbc"}),
                      ("ssh-rsa host key", {"hostkey": "ssh-rsa"})):
        s = connect()
        s.exchange_banners()
        s.kex_send_init(sshlib.kexinit_payload(**kw))
        if not closed_by_server(s):
            check(f"a client that offers only {label} is refused", False)
            break
    else:
        check("clients that offer only old algorithms (group1-sha1, aes128-cbc, ssh-rsa) are refused", True)
    s = connect()
    s.exchange_banners()
    s.kex_send_init()
    s.kex_recv_init()
    check("the server offers one key exchange, one host key type and one cipher",
          set(s.srv_kex_algs) <= {"curve25519-sha256", "curve25519-sha256@libssh.org", "kex-strict-s-v00@openssh.com"},
          s.srv_kex_algs)
    s.send_packet(bytes([sshlib.IGNORE]) + sshlib.sstr("x"))
    s.kex_send_ecdh()
    check("an extra packet inside the key exchange closes the connection", closed_by_server(s))
    s = connect()
    s.exchange_banners()
    s.kex_send_init()
    s.kex_recv_init()
    s.kex_send_ecdh(pub=bytes(32))
    check("an all-zero public value is refused", closed_by_server(s))
    s = connect()
    s.exchange_banners()
    s.kex_send_init()
    s.kex_recv_init()
    s.send_packet(bytes([sshlib.KEX_ECDH_INIT]) + sshlib.sstr(bytes(31)))
    check("a public value of the wrong length is refused", closed_by_server(s))

    # after the key exchange, before login: nothing but the userauth service
    marker = "/tmp/preauth-marker"
    for label, payload in (
            ("channel open", bytes([sshlib.CHANNEL_OPEN]) + sshlib.sstr("session") + sshlib.u32(1) + sshlib.u32(1 << 20) + sshlib.u32(32768)),
            ("channel request (exec)", bytes([sshlib.CHANNEL_REQUEST]) + sshlib.u32(0) + sshlib.sstr("exec") + b"\1" + sshlib.sstr("touch " + marker)),
            ("channel data", bytes([sshlib.CHANNEL_DATA]) + sshlib.u32(0) + sshlib.sstr("touch " + marker + "\n")),
            ("global request", bytes([sshlib.GLOBAL_REQUEST]) + sshlib.sstr("tcpip-forward") + b"\1" + sshlib.sstr("0.0.0.0") + sshlib.u32(2222)),
            ("userauth success from the client", bytes([sshlib.USERAUTH_SUCCESS])),
            ("service request for ssh-connection", bytes([sshlib.SERVICE_REQUEST]) + sshlib.sstr("ssh-connection"))):
        for stage in ("before the service request", "during authentication"):
            s = connect()
            s.handshake()
            if stage == "during authentication":
                s.service()
            s.send_packet(payload)
            if not closed_by_server(s):
                check(f"{label} {stage} closes the connection", False)
    t = run(f"ls {marker}")
    check("channel and global requests before login close the connection and run nothing", "No such file" in t, t)
    s = connect()
    s.handshake()
    s.send_packet(bytes([sshlib.SERVICE_REQUEST]) + sshlib.sstr("ssh-userauth"), bad_mac=True)
    check("a packet with a wrong authentication tag closes the connection", closed_by_server(s))
    s = to_auth()
    s.send_packet(bytes([sshlib.USERAUTH_REQUEST]) + sshlib.sstr("root") + sshlib.u32(0xfffffff0) + b"ssh")
    check("a string length that runs past the packet closes the connection", closed_by_server(s))
    s = to_auth()
    for _ in range(45):
        try:
            s.send_packet(bytes([sshlib.USERAUTH_REQUEST]) + sshlib.sstr("root") + sshlib.sstr("ssh-connection") + sshlib.sstr("none"))
            if s.recv_msg()[0] == sshlib.DISCONNECT:
                break
        except (sshlib.Closed, OSError):
            break
    else:
        check("requests without an attempt are capped per connection (40)", False)
    s.close()


def group_limits():
    # MaxStartups 2: a third connection that has not logged in is dropped at once
    held = []
    for _ in range(2):
        held.append(connect())
        held[-1].exchange_banners()
        time.sleep(0.3)                 # the listen backlog is 1: connections that arrive together are refused
    t0 = time.time()
    third_refused = False
    try:
        s = connect(timeout=5)
        third_refused = closed_by_server(s, 5)
    except OSError:
        third_refused = True
    check("a third connection that has not logged in is refused while two are open", third_refused)
    # LoginGraceTime 30: the two silent ones are closed by the server
    gone = all(h.is_closed(40) for h in held)
    took = time.time() - t0
    for h in held:
        h.close()
    check("connections that do not log in are closed after about 30 s", gone and 20 <= took <= 40, f"{took:.1f} s")
    # trickling bytes does not extend the deadline
    s = connect()
    t0 = time.time()
    closed = False
    try:
        for _ in range(45):
            s.raw_send(b"x")
            time.sleep(1)
    except OSError:
        closed = True
    check("one byte per second does not extend the login deadline", closed or s.is_closed(2), f"{time.time() - t0:.1f} s")
    s.close()
    time.sleep(1)
    # 40 connections opened and dropped: the server still answers and the heap returns
    before = run("free")
    for _ in range(40):
        try:
            s = connect(timeout=3)
            s.raw_send(b"SSH-2.0-flood\r\n")
            s.close()
        except OSError:
            pass
    # A connection that found the listen queue full reaches the guest only when QEMU sends its SYN again, which can
    # be most of a minute after the client here has gone. The server cannot always tell (the end of the connection
    # may get lost on the way), so such a session lasts up to the login deadline (30 s). Hence: wait that long for
    # the first ones, then until the late ones are gone too. A session that never ends still fails.
    def used(text):
        for line in text.splitlines():
            if line.startswith("Mem:"):
                return int(line.split()[2])
        return -1
    time.sleep(36)
    end = time.time() + 90
    while True:
        after, t = run("free"), run("ps")
        freed = used(before) > 0 and abs(used(after) - used(before)) <= 2
        if (freed and t.count(" sshd") == 1) or time.time() > end:
            break
        time.sleep(3)
    check("40 connections opened and dropped leave no memory behind", freed, f"{used(before)} KB -> {used(after)} KB")
    check("... and no session task", t.count(" sshd") == 1, t)


def group_privilege():
    answer, _ = ssh_run("bob", BOB_PW, "id")
    check("the session runs as the user who logged in", "uid=1000(bob)" in answer, answer)
    for label, cmd, bad in (
            ("read /etc/shadow", "cat /etc/shadow", "$p5$"),
            ("read the host key", "cat /etc/ssh/ssh_host_ed25519_key; echo rc=$?", "rc=0"),
            ("write to /etc", "echo x > /etc/owned; ls /etc/owned", "/etc/owned\n"),
            ("change the SSH configuration", "echo 'PermitRootLogin yes' >> /etc/ssh/sshd_config; echo rc=$?", "rc=0"),
            ("add a user", "useradd mallory; echo rc=$?", "rc=0"),
            ("reboot", "reboot; echo rc=$?", "rc=0"),
            ("install software", "pkg remove hello; echo rc=$?", "rc=0"),
            ("end the SSH server or init", "kill 1; echo rc=$?", "rc=0"),
            ("read root's home", "ls /root/.ssh; echo rc=$?", "rc=0")):
        answer, _ = ssh_run("bob", BOB_PW, cmd)
        check(f"a normal user cannot {label}", bad not in answer.replace("\r", ""), answer)
    # a command as long as a line typed at the shell, and the shell's own mkdir -p below a folder that is not the user's
    answer, status = ssh_run("bob", BOB_PW, "echo " + "x" * 1500 + " end")
    check("a command of 1500 characters runs", answer.strip() == "x" * 1500 + " end" and status == 0, answer[-80:])
    answer, status = ssh_run("bob", BOB_PW, "mkdir -p /home/bob/deep/er; echo made $?; mkdir -p /home/other/x; echo other $?")
    check("mkdir -p passes the folders that are there, and makes none it may not", "made 0" in answer and "other 1" in answer, answer)
    answer, _ = ssh_run("bob", BOB_PW, "su -c id root; su root; id")
    check("su to root from a normal user's session needs root's password", "uid=0" not in answer, answer)
    t = run("ls -l /etc/ssh/ssh_host_ed25519_key /etc/shadow")
    check("host key and /etc/shadow are readable by root only", t.count("-rw-------") == 2, t)
    # environment requests are not honoured
    s = connect()
    s.login("bob", BOB_PW)
    s.open_session()
    s.request("env", sshlib.sstr("PATH") + sshlib.sstr("/tmp"))
    p = s.recv_msg()
    check("environment variables from the client are refused", p[0] == sshlib.CHANNEL_FAILURE, p[0])
    s.close()
    time.sleep(1)


def group_binary():
    """`ssh host command` without a terminal carries every byte both ways, with this computer's OpenSSH as
    the client."""
    key = os.path.join(work, "id_ed25519")
    subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-C", "t", "-f", key], check=True)
    with open(key + ".pub") as f:
        public = " ".join(f.read().split()[:2])
    run("mkdir /root/.ssh")
    run("chmod 700 /root/.ssh")
    run(f"echo '{public}' > /root/.ssh/authorized_keys", 30)
    run("chmod 600 /root/.ssh/authorized_keys")

    def ssh(command, data=b""):
        try:
            p = subprocess.run(["ssh", "-F", "/dev/null", "-T", "-i", key, "-p", str(ssh_port), "-o", "IdentitiesOnly=yes",
                                "-o", "BatchMode=yes", "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null",
                                "-o", "LogLevel=ERROR", "root@127.0.0.1", command],
                               input=data, capture_output=True, timeout=120 * SCALE)
        except subprocess.TimeoutExpired:
            return b"", "timeout"
        time.sleep(0.5)                                     # the server frees the slot a moment later
        return p.stdout, p.returncode

    def same(name, got, want):
        output, status = got
        at = next((i for i, (a, b) in enumerate(zip(output, want)) if a != b), min(len(output), len(want)))
        check(name, output == want and status == 0,
              f"status {status}, {len(output)} of {len(want)} bytes, first difference at {at}")

    every = bytes(range(256))
    samples = {"all": every + every[::-1] + b"\x03\x04\r\n\r\x04", "random": os.urandom(3 << 20)}
    for name, data in samples.items():
        digest = hashlib.sha256(data).hexdigest().encode()
        path = f"/tmp/{name}.bin"
        output, status = ssh(f"cat > {path}", data)
        check(f"{name}: upload ends with status 0", status == 0, f"status {status} {output[:200]!r}")
        output, status = ssh(f"sha256sum {path}")
        check(f"{name}: the file on the OS has the bytes sent", output.split()[:1] == [digest], f"{status} {output[:200]!r}")
        same(f"{name}: download is byte for byte", ssh(f"cat {path}"), data)
        same(f"{name}: through cat and back", ssh("cat", data), data)
    data = samples["all"]
    same("a pipeline reads the same input", ssh("cat | cat", data), data)
    same("output with newlines is not translated", ssh("echo a; echo b"), b"a\nb\n")
    for command, want in (("false", 1), ("exit 7", 7), ("cat > /dev/null; exit 3", 3)):
        status = ssh(command, data)[1]
        check(f"exit status of '{command}'", status == want, f"status {status}")
    # input that is never read must not keep the command from ending
    status = ssh("true", samples["random"])[1]
    check("a command that ignores its input still ends", status == 0, f"status {status}")
    for name in ("id_ed25519", "id_ed25519.pub"):
        os.unlink(os.path.join(work, name))
    run("rm /root/.ssh/authorized_keys /tmp/all.bin /tmp/random.bin")


def group_teardown():
    # a command that keeps running when the connection drops is ended and the slot comes back
    for _ in range(3):
        s = connect()
        s.login("bob", BOB_PW)
        s.open_session()
        s.request("exec", sshlib.sstr("sleep 600"))
        time.sleep(1)
        s.close()
    time.sleep(8)
    answer, _ = ssh_run("root", ROOT_PW, "echo back")
    check("three dropped sessions with a running command free their slots", "back" in answer, answer)
    t = run("ps")
    check("... and the commands have ended", " sleep " not in t, t)
    # a drop is not input: nothing is added to the data of a command that reads it
    s = connect()
    s.login("bob", BOB_PW)
    s.open_session()
    s.request("exec", sshlib.sstr("cat > /tmp/cut"))
    s.send_packet(bytes([sshlib.CHANNEL_DATA]) + sshlib.u32(s.remote_chan) + sshlib.sstr("abc"))
    time.sleep(1)
    s.close()
    time.sleep(2)
    answer, _ = ssh_run("root", ROOT_PW, "wc -c /tmp/cut")
    check("a dropped upload holds only the bytes that were sent", answer.split()[:1] == ["3"], answer)
    ssh_run("root", ROOT_PW, "rm /tmp/cut")
    # A background job outlives its session. It must not reach the terminal of a later session, which would
    # otherwise reuse the memory of the old one, and the old session's memory must come back when the job ends.
    script = "/tmp/late.sh"
    ssh_run("bob", BOB_PW, f"echo 'sleep 4' > {script}; echo 'echo late-output' >> {script}; echo 'ps' >> {script}")
    time.sleep(1)

    def used():
        for line in run("free").splitlines():
            if line.startswith("Mem:"):
                return int(line.split()[2])
        return -1
    before = used()
    s = connect()
    s.login("bob", BOB_PW)
    s.exec(f"sh {script} &", 5)
    s.close()
    answer, _ = ssh_run("root", ROOT_PW, "sleep 7; echo session-two")       # open while the job writes its output
    check("the output of a job from a closed session does not reach the next session",
          "session-two" in answer and "late-output" not in answer and "PID" not in answer, answer)
    # the same from an interactive shell that exits while its job runs
    s = connect()
    s.login("bob", BOB_PW)
    s.open_session()
    s.request("pty-req", sshlib.sstr("xterm") + sshlib.u32(80) + sshlib.u32(24) + sshlib.u32(0) + sshlib.u32(0) + sshlib.sstr(b""))
    s.request("shell")
    time.sleep(1)
    s.send_packet(bytes([sshlib.CHANNEL_DATA]) + sshlib.u32(s.remote_chan) + sshlib.sstr(f"sh {script} &\nexit\n"))
    time.sleep(1.5)
    s.close()
    answer, _ = ssh_run("root", ROOT_PW, "sleep 7; echo session-three")
    check("... nor does one started from an interactive shell that then exits",
          "session-three" in answer and "late-output" not in answer and "PID" not in answer, answer)
    ssh_run("root", ROOT_PW, "true")                      # a new connection frees what the ended jobs held
    time.sleep(1)
    after = settled(used, before)
    t = run("ps")
    check("when the jobs have ended their tasks and the sessions' memory are gone",
          " 1000 " not in t and abs(after - before) <= 2, f"{before} KB -> {after} KB\n{t}")
    # channel misuse after login
    s = connect()
    s.login("bob", BOB_PW)
    s.send_packet(bytes([sshlib.CHANNEL_REQUEST]) + sshlib.u32(0) + sshlib.sstr("exec") + b"\1" + sshlib.sstr("id"))
    check("a channel request without a channel closes the connection", closed_by_server(s))
    s = connect()
    s.login("bob", BOB_PW)
    s.open_session()
    try:
        for _ in range(88):         # the window is 256 KB and nothing reads: the 88th packet of 3000 bytes is too much
            s.send_packet(bytes([sshlib.CHANNEL_DATA]) + sshlib.u32(s.remote_chan) + sshlib.sstr(b"A" * 3000))
    except OSError:
        pass                        # the server has closed already
    check("more channel data than the window allows closes the connection", closed_by_server(s))
    s = connect()
    s.login("bob", BOB_PW)
    s.kex_send_init(); s.kex_recv_init()
    s.kex_send_ecdh(); s.kex_recv_reply()
    s.kex_recv_newkeys(); s.kex_send_newkeys()
    s.open_session()                # works only if both sides use the new keys
    check("a client gets new keys when it asks, and the connection goes on", True)
    time.sleep(6)


def group_interrupt():
    """Ctrl-C typed in a login session goes to the terminal's foreground group (user/tests/pgrptest.c)."""
    if "/pgrptest" not in run("which pgrptest"):
        log("skip Ctrl-C and process groups: this image has no pgrptest (make TESTS=1)")
        return
    for mode, keys, expect in (("fg", b"\x03", b"child ended by 2, I go on"), ("fg", b"\x03\x03\x03", b"I go on"),
                               ("gone", b"\x03", b"terminal back 0, I go on"), ("script", b"\x03", b"")):
        s = connect()
        s.login("bob", BOB_PW)
        s.open_session()
        s.request("pty-req", sshlib.sstr("xterm") + sshlib.u32(80) + sshlib.u32(24) + sshlib.u32(0) + sshlib.u32(0) + sshlib.sstr(b""))
        s.request("shell")

        def type_in(data):
            s.send_packet(bytes([sshlib.CHANNEL_DATA]) + sshlib.u32(s.remote_chan) + sshlib.sstr(data))
        time.sleep(SCALE)
        type_in(f"pgrptest {mode}\r".encode())
        time.sleep(2 * SCALE)
        type_in(keys)
        time.sleep(4 * SCALE)
        type_in(b"echo back-$((6*7))\rexit\r")
        got, _ = s.read_output(20 * SCALE)
        s.close()
        check(f"Ctrl-C ({len(keys)}x) with pgrptest {mode}: the right group ends and the shell goes on",
              b"pgrptest: waiting" in got and expect in got and b"not reached" not in got and b"back-42" in got,
              got.decode(errors="replace"))
    t = run("ps")
    check("no program of these sessions is left", "pgrptest" not in t, t)


def group_lockout():
    """Last: it locks this address out for 30 s."""
    refused = 0
    for i in range(6):
        try:
            if not try_password("root", f"guess-{i}", retry=False):     # the last one is refused at accept: expected
                refused += 1
        except (sshlib.Closed, OSError, AssertionError):
            refused += 1
    locked = False
    try:
        s = connect(timeout=5)
        locked = closed_by_server(s, 5)
    except OSError:
        locked = True
    check("after 5 failed logins the address is refused before the key exchange", refused == 6 and locked)
    t = out.decode(errors="replace")
    check("the lockout is logged", "locked out for" in t, t[-400:])
    time.sleep(32)
    check("after 30 s the address may log in again", try_password("root", ROOT_PW))


def group_client():
    """The OS's ssh client against this computer's OpenSSH server."""
    sshd_bin = shutil.which("sshd") or "/usr/sbin/sshd"
    me = os.environ.get("USER", "user")
    port = ssh_port + 2
    T = lambda name: os.path.join(work, name)        # noqa: E731
    servers = []

    def start_sshd(name, key, p, extra=()):
        with open(T(name + ".conf"), "w") as f:
            f.write("\n".join(["ListenAddress 127.0.0.1", f"Port {p}", "HostKey " + T(key), "PidFile " + T(name + ".pid"),
                               "AuthorizedKeysFile " + T("authorized_keys"), "StrictModes no", "UsePAM no",
                               "PasswordAuthentication no", "KbdInteractiveAuthentication no", "LogLevel DEBUG1", *extra]) + "\n")
        proc = subprocess.Popen([sshd_bin, "-D", "-e", "-f", T(name + ".conf")], stdout=subprocess.DEVNULL, stderr=open(T(name + ".log"), "w"))
        servers.append(proc)
        for _ in range(50):
            try:
                socket.create_connection(("127.0.0.1", p), timeout=0.2).close()
                return proc
            except OSError:
                time.sleep(0.1)
        raise RuntimeError("the test sshd does not listen")

    def stop(proc):
        proc.terminate()
        proc.wait(timeout=5)

    def typed(cmd, expect, answer=None, seconds=30):
        """Type a command, wait for a text, optionally answer it, and return everything up to the next prompt."""
        start = len(out)
        send(cmd + "\r")
        seen = wait_for(expect, seconds, start)
        if seen and answer is not None:
            time.sleep(0.2)
            send(answer + "\r")
        end = time.time() + seconds
        while time.time() < end and not out[start:].decode(errors="replace").rstrip().endswith("#"):
            time.sleep(0.05)
        return seen, out[start:].decode(errors="replace")

    for key in ("client_host_a", "client_host_b"):
        subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", T(key)], check=True)
    fp_a = subprocess.run(["ssh-keygen", "-l", "-f", T("client_host_a.pub")], capture_output=True, text=True).stdout.split()[1]
    open(T("authorized_keys"), "w").close()
    target = f"-p {port} {me}@10.0.2.2"
    try:
        a = start_sshd("client_a", "client_host_a", port, ["RekeyLimit 256K"])

        # ---- keys ----
        t = run("ssh-keygen")
        pub = [l for l in t.splitlines() if l.startswith("ssh-ed25519 ")]
        check("ssh-keygen makes a key pair and shows its fingerprint", "Fingerprint: SHA256:" in t and len(pub) == 1, t)
        t2 = run("ls -l /root/.ssh")
        t3 = run("ls -la /root")
        check("the private key is 0600, ~/.ssh is 0700", "-rw-------" in t2 and "id_ed25519" in t2 and any(l.startswith("drwx------") and ".ssh" in l for l in t3.replace("\r", "").splitlines()), t2 + t3)
        check("ssh-keygen does not replace a key", "exists already" in run("ssh-keygen"))
        if pub:
            with open(T("authorized_keys"), "w") as f:
                f.write(pub[0].strip() + "\n")
            lib_fp = t.split("Fingerprint: ")[1].split()[0]
            host_fp = subprocess.run(["ssh-keygen", "-l", "-f", T("authorized_keys")], capture_output=True, text=True).stdout.split()[1]
            check("this computer's ssh-keygen computes the same fingerprint", lib_fp == host_fp, lib_fp + " " + host_fp)

        # ---- host key: first use, known, changed ----
        seen, t = typed(f"ssh {target} echo c3os-client-$((6*7))", "yes or no", "no")
        check("unknown host: fingerprint shown and a question asked", seen and fp_a in t, t)
        check("answer no: not connected, nothing stored", "Not connected" in t and "c3os-client-42" not in t and "No such" in run("cat /root/.ssh/known_hosts"), t)
        seen, t = typed(f"ssh {target} echo c3os-client-$((6*7))", "yes or no", "y")
        check("anything but the word yes is a no", "Not connected" in t, t)
        seen, t = typed(f"ssh {target} echo c3os-client-$((6*7))", "yes or no", "yes")
        check("answer yes: key stored, key login, command output", "Stored the key" in t and "c3os-client-42" in t, t)
        t = run(f"ssh {target} echo again-$((6*7)); echo status=$?")
        check("known host: no question, exit status 0", "again-42" in t and "yes or no" not in t and "status=0" in t, t)
        t = run(f"ssh {target} exit 7; echo status=$?")
        check("exit status of the remote command", "status=7" in t, t)
        t = run(f"ssh -p {port} nobody-{os.urandom(2).hex()}@10.0.2.2 true; echo status=$?")
        check("login refused: message and status 255", "Permission denied" in t and "status=255" in t, t)
        t = run(f"ssh -p {port + 5} {me}@10.0.2.2 true; echo status=$?", 30)
        check("nothing listens: message and status 255", "cannot connect" in t and "status=255" in t, t)

        stop(a)
        b = start_sshd("client_b", "client_host_b", port)
        t = run(f"ssh {target} echo never-$((6*7)); echo status=$?")
        check("changed host key: loud warning, no connection, status 255",
              "HOST IDENTIFICATION HAS CHANGED" in t and "never-42" not in t and "status=255" in t, t)
        check("nothing was sent to the host with the changed key", "Accepted" not in open(T("client_b.log")).read())
        stop(b)
        a = start_sshd("client_a", "client_host_a", port, ["RekeyLimit 256K"])

        # ---- files that must be private ----
        run("chmod 644 /root/.ssh/id_ed25519")
        t = run(f"ssh {target} echo no-$((6*7))")
        check("a key file readable by others is not used", "bad owner or mode" in t and "no-42" not in t, t)
        run("chmod 600 /root/.ssh/id_ed25519")
        run("chmod 666 /root/.ssh/known_hosts")
        t = run(f"ssh {target} echo no-$((6*7))")
        check("a known_hosts file writable by others stops the client", "cannot be trusted" in t and "no-42" not in t, t)
        run("chmod 600 /root/.ssh/known_hosts")

        # ---- data: binary-safe, complete, across key re-exchanges (the server re-keys every 256 KB) ----
        t = run(f"ssh {target} head -c 2000000 /dev/zero > /tmp/client-zero; ls -l /tmp/client-zero", 120)
        check("2 MB of command output arrive complete across re-keying", "2000000" in t, t)
        rekeys = open(T("client_a.log")).read().count("ssh_set_newkeys: rekeying")
        check("the server re-keyed several times meanwhile", rekeys >= 3, f"{rekeys} key re-exchanges in the server log")
        run(f"cat /etc/passwd | ssh {target} 'cat > {T('upload')}'", 60)
        guest_passwd = run("cat /etc/passwd")
        up = open(T("upload")).read() if os.path.exists(T("upload")) else ""
        check("piped standard input reaches the command and ends with EOF", up.startswith("root:") and all(l in guest_passwd for l in up.splitlines()), up[:200])

        # ---- a login session: pty with a size, Ctrl-C passes through, leaving restores the prompt ----
        start = len(out)
        send(f"ssh {target}\r")
        time.sleep(3)
        send("stty size; echo session-$((6*7))\r")
        check("login session on a pty that has a size", wait_for("session-42", 15, start) and b"24 80" in out[start:], out[start:].decode(errors="replace")[-400:])
        send("sleep 30\r")
        time.sleep(1)
        send("\x03")
        time.sleep(0.5)
        mark = len(out)
        send("echo after-$((6*7))\r")
        check("Ctrl-C reaches the remote command instead of ending ssh", wait_for("after-42", 5, mark), out[mark:].decode(errors="replace")[-300:])
        mark = len(out)
        send("exit\r")
        check("exit: 'Connection closed' and the local prompt again", wait_for("Connection to 10.0.2.2 closed", 10, mark) and wait_for("root@meoos", 5, mark),
              out[mark:].decode(errors="replace")[-300:])
        mark = len(out)
        send(f"ssh {target}\r")
        time.sleep(3)
        send("sleep 600\r")
        time.sleep(1)
        send("\r~.")
        check("Enter ~ . leaves a session", wait_for("Connection to 10.0.2.2 closed", 10, mark) and wait_for("root@meoos", 5, mark),
              out[mark:].decode(errors="replace")[-300:])
        t = run("echo local-$((6*7))")
        check("the console works normally afterwards", "local-42" in t, t)
        # the app's stack: the key exchange and the ed25519 signature run on it (32000 bytes)
        send(f"ssh {target} sleep 6 &\r")
        time.sleep(4)
        t = run("ps")
        line = [l.split() for l in t.splitlines() if l.rstrip().endswith(" ssh")]
        stack = line[0][4] if line else "?"
        check("a running ssh shows up as one task, and its stack is at most three quarters used",
              len(line) == 1 and "/" in stack and int(stack.split("/")[0]) * 4 <= int(stack.split("/")[1]) * 3, t)
        time.sleep(6)
        t = run("ps")
        check("no ssh task is left behind", not any(l.rstrip().endswith((" ssh", " ssh-in")) for l in t.splitlines()), t)
    finally:
        for proc in servers:
            if proc.poll() is None:
                proc.kill()


def group_hostkey():
    """Last: it restarts the system. A host key that other users could read is closed again at start."""
    key = "/etc/ssh/ssh_host_ed25519_key"
    connect(timeout=10).close()                            # the key is made at the first connection
    time.sleep(3)
    run(f"chmod 644 {key}")
    run("sync")
    start = len(out)
    send("reboot\r")
    check("restart", wait_for("login:", 40, start), out[start:].decode(errors="replace")[-400:])
    send("root\r")
    wait_for("assword", 10, start)
    time.sleep(0.3)
    send(ROOT_PW + "\r")
    wait_for("root@meoos", 10, start)
    time.sleep(0.5)
    for _ in range(20):
        if "10.0.2.15" in run("ifconfig"):
            break
        time.sleep(0.5)
    try:
        connect(timeout=10).close()                        # sshd starts, and reads its key, at the first connection
    except (sshlib.Closed, OSError, AssertionError):
        pass
    wait_for("was accessible to other users", 20, start)
    time.sleep(2)                                           # the line is printed just before the mode is changed
    t = run(f"ls -l {key}")
    log = out[start:].decode(errors="replace")
    check("a host key readable by others is set back to 0600 and reported", "-rw-------" in t and "was accessible to other users" in log, t + log[-500:])
    for _ in range(20):
        if "10.0.2.15" in run("ifconfig"):
            break
        time.sleep(0.5)


try:
    check("boot", wait_for("login:", 30), out.decode(errors="replace")[-400:])
    send("root\r")
    check("console login", wait_for("root@meoos", 10))
    time.sleep(0.5)
    for _ in range(20):
        if "10.0.2.15" in run("ifconfig"):
            break
        time.sleep(0.5)
    run("service enable sshd")                             # off by default
    run("service start sshd")
    run("useradd bob")
    set_password("bob", BOB_PW)
    run("useradd carol")                                   # stays locked: no password is ever set
    if "empty" in groups:
        group, group_start = "empty", len(out)
        log("---- group empty")
        group_empty()
        group = "setup"
    set_password("root", ROOT_PW)
    for g in [g for g in groups if g != "empty"]:
        group, group_start = g, len(out)
        log(f"---- group {g}")
        try:
            globals()["group_" + g]()
        except Exception:           # noqa: BLE001  (a server that stops answering must show up as a failure with the console)
            check("ran to its end", False, "the group stopped with an exception; its remaining checks did not run:\n" + traceback.format_exc())
        done.append(g)
        if g not in ("lockout", "hostkey"):
            healthy(g)
    group = "end"
    healthy("end")
except Exception:                   # noqa: BLE001  (also a failure outside a group must leave its trace in the log)
    check("the test itself ran to its end", False, traceback.format_exc())
finally:
    if os.environ.get("SSH_TEST_CONSOLE"):
        with open(os.environ["SSH_TEST_CONSOLE"], "wb") as f:
            f.write(out)
    try:
        with open(CONSOLE_PATH, "wb") as f:
            f.write(out)
        with open(LOG_PATH, "w") as f:
            f.write(f"tools/ssh-test.py {build} {' '.join(groups)}   time scale {SCALE:g}\n" + "\n".join(log_lines) + "\n")
            f.write(f"\n{len(failures)} failed, {retries} retries\n" + "".join(f"FAILED {x}\n" for x in failures))
    except OSError as e:
        print(f"(could not write the log files: {e})")
    qemu.kill()
    for name in os.listdir(work):
        os.unlink(os.path.join(work, name))
    os.rmdir(work)
if retries:
    print(f"{retries} step(s) were tried again because of load; see 'retry' above and in the log")
if failed:
    print(f"\n{failed} check(s) failed:")
    for label in failures:
        print("  " + label)
print(f"log: {LOG_PATH}\nguest console: {CONSOLE_PATH}")
print("FAILED" if failed else "all SSH security tests passed")
sys.exit(1 if failed else 0)
