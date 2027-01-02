#!/usr/bin/env python3
"""Regression test of the network in QEMU (docs/network/network.md).

usage: tools/net-test.py [build directory] [--denied] [--stress] [--shot file.ppm]
       (default build directory: build-arm64; the test builds its image in <build directory>-tests with
       `make TESTS=1`, which adds the C test programs of user/tests)

Boots the kernel without a window on a fresh disk, logs in on the serial console and checks DHCP, DNS,
the random number generator, TCP and UDP from a Rust program, the socket system calls from a C process
(socktest, only in a tree with the process layer) and a password login over ssh.

Needs Internet access (example.com), OpenSSH on this computer and three free ports on 127.0.0.1:
NET_TEST_PORT (default 52200) for ssh, the next one for a UDP echo service, the one after for http.

--denied   also copies socktest to /tmp (scp) and checks that every network call is refused there. Only
           meaningful when the tree has a sandbox that withholds the network permission from programs
           started from /tmp.
--stress   also kills a process 20 times in the middle of connect and send calls. Expected to fail until
           the network code postpones a kill while it is inside lwIP (see the comment at the test).
--shot     opens the Network pane of System Settings and saves a screenshot of it."""
import json
import os
import re
import socket
import stat
import subprocess
import sys
import tempfile
import threading
import time

args = [a for a in sys.argv[1:] if not a.startswith("--")]
denied = "--denied" in sys.argv
stress = "--stress" in sys.argv
shot = sys.argv[sys.argv.index("--shot") + 1] if "--shot" in sys.argv else None
if shot:
    args.remove(shot)
# socktest is a test program (user/tests): the image that has it is built here, in <build directory>-tests
build = (args[0] if args else "build-arm64").rstrip("/") + "-tests"
root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
image = os.environ.get("C3_TEST_IMAGE")      # the image of a test round (tools/test-round.py): nothing to build
if image:
    build = image
made = None if image else subprocess.run(["nice", "make", "-C", root, "-j7", "BUILD=" + build, "TESTS=1"], capture_output=True, text=True)
if made and made.returncode:
    sys.exit("net-test: the build failed:\n" + (made.stdout + made.stderr)[-3000:])
build = build if os.path.isabs(build) else os.path.join(root, build)
ssh_port = int(os.environ.get("NET_TEST_PORT", "52200"))
echo_port, http_port = ssh_port + 1, ssh_port + 2
PASSWORD = "net-test-" + os.urandom(4).hex()

work = tempfile.mkdtemp(prefix="c3os-net-test-")
disk = os.path.join(work, "disk.img")
with open(disk, "wb") as f:
    f.truncate(64 << 20)
qmp_path = os.path.join(work, "qmp")
qemu = subprocess.Popen(
    ["qemu-system-aarch64", "-M", "virt,gic-version=2", "-cpu", "cortex-a57", "-smp", os.environ.get("QEMU_SMP", "2"), "-m", "128M",
     "-kernel", os.path.join(build, "c3os.elf"), "-device", "ramfb", "-device", "virtio-keyboard-device",
     "-device", "virtio-tablet-device", "-global", "virtio-mmio.force-legacy=false",
     "-drive", f"file={disk},if=none,format=raw,id=hd0", "-device", "virtio-blk-device,drive=hd0",
     "-netdev", f"user,id=n0,hostfwd=tcp:127.0.0.1:{ssh_port}-:22,hostfwd=tcp:127.0.0.1:{http_port}-:80",
     "-device", "virtio-net-device,netdev=n0", "-device", "virtio-rng-device",
     "-qmp", f"unix:{qmp_path},server,nowait",
     "-display", "none", "-serial", "stdio", "-monitor", "none"],
    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
out = bytearray()


def reader():
    while True:
        data = qemu.stdout.read1(4096)
        if not data:
            break
        out.extend(data)


def udp_echo():
    """The echo service socktest and nettest talk to: answers "echo:" + the datagram."""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", echo_port))
    while True:
        data, peer = s.recvfrom(2048)
        s.sendto(b"echo:" + data, peer)


threading.Thread(target=reader, daemon=True).start()
threading.Thread(target=udp_echo, daemon=True).start()


def wait_for(text, seconds, start=0):
    end = time.time() + seconds
    while time.time() < end:
        if text.encode() in out[start:]:
            return True
        time.sleep(0.05)
    return False


def send(text):
    qemu.stdin.write(text.encode())
    qemu.stdin.flush()


def run(cmd, seconds=20):
    """Type a command and return what it printed up to the next prompt."""
    start = len(out)
    send(cmd + "\r")
    end = time.time() + seconds
    while time.time() < end:
        text = out[start:].decode(errors="replace")
        if text.count("root@meoos") >= 1 and text.rstrip().endswith("#"):
            return text
        time.sleep(0.05)
    return out[start:].decode(errors="replace")


def qmp(command, **arguments):
    s = socket.socket(socket.AF_UNIX)
    s.connect(qmp_path)
    f = s.makefile("rw")
    f.readline()
    for msg in ({"execute": "qmp_capabilities"}, {"execute": command, "arguments": arguments}):
        f.write(json.dumps(msg) + "\n")
        f.flush()
        while "return" not in (line := f.readline()) and "error" not in line:
            pass
    s.close()
    return line


def ssh_env():
    """Environment that makes OpenSSH take the password from a helper instead of asking on a terminal."""
    askpass = os.path.join(work, "askpass")
    with open(askpass, "w") as f:
        f.write("#!/bin/sh\necho '" + PASSWORD + "'\n")
    os.chmod(askpass, stat.S_IRWXU)
    return dict(os.environ, SSH_ASKPASS=askpass, SSH_ASKPASS_REQUIRE="force", DISPLAY="none")


def ssh_base(program, port_option):
    return [program, port_option, str(ssh_port), "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null",
            "-o", "PreferredAuthentications=password", "-o", "PubkeyAuthentication=no", "-o", "ConnectTimeout=15",
            "-o", "LogLevel=ERROR"]


def ssh(command):
    """Run one command in the guest over ssh with the password; returns its output."""
    p = subprocess.run(ssh_base("ssh", "-p") + ["root@127.0.0.1", command], env=ssh_env(), stdin=subprocess.DEVNULL,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60)
    return p.stdout.decode(errors="replace")


failed = 0


def check(name, ok, detail=""):
    global failed
    print(("ok   " if ok else "FAIL ") + name + (("\n     " + detail.strip().replace("\n", "\n     ")) if not ok and detail else ""))
    failed += 0 if ok else 1


try:
    check("boot", wait_for("login:", 30), out.decode(errors="replace")[-400:])
    wait_for("[gui]", 10)
    send("root\r")
    check("login", wait_for("root@meoos", 10))
    time.sleep(0.5)

    t = ""
    for _ in range(20):                                    # the lease arrives a moment after the boot
        t = run("ifconfig")
        if "10.0.2.15" in t:
            break
        time.sleep(0.5)
    check("DHCP lease (10.0.2.15)", "10.0.2.15" in t, t)
    t = run("service enable sshd; service start sshd; echo rc=$?")         # off by default
    check("sshd can be switched on from the console", "rc=0" in t.split("echo rc=$?", 1)[-1], t)
    t = run("cat /etc/resolv.conf")
    check("/etc/resolv.conf has the server from DHCP", "10.0.2.3" in t, t)
    t = run("nslookup example.com", 15)
    check("DNS (nslookup example.com)", re.search(r"\d+\.\d+\.\d+\.\d+", t.split("nslookup example.com", 1)[-1]) is not None, t)
    t = run("ping -c 2 10.0.2.2", 15)
    check("ping the gateway", "time=" in t or "bytes from" in t, t)
    t = run("rng test", 30)
    check("rng test", "FAIL" not in t and "fail" not in t and ("pass" in t.lower() or "ok" in t.lower()), t)

    t = run("nettest example.com", 30)
    check("Rust: resolve + TCP request (nettest)", "HTTP/1." in t and "nettest:" not in t.split("\n", 1)[-1], t)
    t = run(f"nettest udp 10.0.2.2 {echo_port} hello", 15)
    check("Rust: UDP round trip (nettest udp)", "echo:hello" in t, t)

    have_socktest = "usage: socktest" in run("socktest")
    if have_socktest:
        t = run(f"socktest example.com 10.0.2.2 {echo_port}", 60)
        n = len(re.findall(r"^\s+ok ", t, re.M))
        check(f"socket system calls from a C process (socktest, {n} checks)", "all checks passed" in t and "FAIL" not in t, t)
        t = run("cat /proc/procs").split("cat /proc/procs", 1)[-1]
        check("no process left behind", "socktest" not in t and "nettest" not in t, t)

        # A process killed while it waits in recvfrom: its socket must come back (the system has ten) and
        # the network must go on working.
        for i in range(12):
            m = re.search(r"\[(\d+)\]", run("socktest wait &"))
            time.sleep(0.3)
            run("kill " + (m.group(1) if m else "0"))
        t = run(f"socktest example.com 10.0.2.2 {echo_port}", 90)
        check("12 processes killed while waiting in recvfrom: sockets are returned, the network works",
              "all checks passed" in t and "FAIL" not in t, t[-600:])

        # A peer that never answers (nobody has this address): the caller's limit, then the system's. 36 s, and more
        # for an address like this one, on the local network: retries wait while a SYN is held for ARP
        for limit, want, low, high in ((2000, -115, 1900, 4000), (0, -110, 30000, 75000)):
            t = run(f"socktest connect 10.0.2.77 81 {limit}", 130)
            m = re.search(r"connect: (-?\d+) after (\d+) ms", t)
            check(f"connect to a silent address, {'limit ' + str(limit) + ' ms' if limit else 'no limit of its own'}: "
                  f"error {want} after {low // 1000}-{high // 1000} s",
                  bool(m) and int(m.group(1)) == want and low <= int(m.group(2)) <= high, t)

        # --stress: a process killed in the middle of connect and send calls. NOT in the default run: a task
        # that is killed while it holds lwIP's core lock, or while a call of its own is in flight, stops the
        # network stack (and with it the task that collects dead tasks). The network code needs to postpone
        # such kills first; until then this is expected to fail.
        if stress:
            for i in range(20):
                m = re.search(r"\[(\d+)\]", run(f"socktest hammer 10.0.2.2 {echo_port} &"))
                time.sleep(0.05 + (i % 7) * 0.03)
                run("kill " + (m.group(1) if m else "0"), 10)
            t = run(f"socktest example.com 10.0.2.2 {echo_port}", 90)
            check("stress: 20 processes killed inside connect/send, the network still works",
                  "all checks passed" in t and "FAIL" not in t, t[-600:])
    else:
        print("skip socktest (no process layer in this build)")

    start = len(out)
    send("passwd\r")
    for _ in range(2):
        if not wait_for("assword", 10, start):
            break
        start = len(out)
        time.sleep(0.2)
        send(PASSWORD + "\r")
    time.sleep(1)
    run("")
    t = ssh("uname -a; ifconfig")
    check("password login over ssh runs a command", "10.0.2.15" in t, t)
    t = ssh("nettest example.com")
    check("a network program started over ssh", "HTTP/1." in t, t)

    # The status word that the top bar reads without a lock (net_status_flags, shown by ifconfig) must follow
    # the cable: carrier off drops the lease, carrier on gets a new one.
    def status():
        return [l.strip() for l in run("ifconfig").replace("\r", "").splitlines() if l.startswith("status:")]

    def status_becomes(text, seconds):
        end = time.time() + seconds
        while time.time() < end:
            if status() == [text]:
                return True
            time.sleep(1)
        return False
    check("status word: online with a DHCP address", status() == ["status: online (ethernet, dhcp)"], status())
    t = qmp("set_link", name="n0", up=False)
    check("cable out: the status word says no link", "error" not in t and status_becomes("status: no link", 15), str(status()) + t)
    t = qmp("set_link", name="n0", up=True)
    check("cable in: online again once DHCP has answered", "error" not in t and status_becomes("status: online (ethernet, dhcp)", 40), str(status()) + t)
    t = run("nettest example.com")
    check("... and the network works again", "HTTP/1." in t, t)

    # Ending a task that is inside the network stack must cost nothing: not the stack (a kill inside lwIP),
    # not a socket (there are 10 in the whole system). Two places a task can be caught in, more often than
    # there are sockets: waiting for an answer in recv (a listener here that accepts and stays silent), and
    # waiting in connect (an address in QEMU's network that nobody has, so the SYN is never answered).
    silent = socket.socket()
    silent.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    silent.bind(("127.0.0.1", ssh_port + 3))
    silent.listen(32)
    held = []
    threading.Thread(target=lambda: [held.append(silent.accept()[0]) for _ in range(64)], daemon=True).start()

    def kill_rounds(target, rounds):
        killed = 0
        for _ in range(rounds):
            send(f"nettest {target} &\r")
            time.sleep(1.5)
            pids = [l.split()[0] for l in run("ps").splitlines() if l.rstrip().endswith(" nettest")]
            for pid in pids:
                run(f"kill {pid}")
                killed += 1
            time.sleep(0.7)
        return killed
    k = kill_rounds(f"10.0.2.2 {ssh_port + 3}", 12)
    check("12 tasks ended while they waited in recv", k == 12 and len(held) >= 12, f"killed {k}, connections seen {len(held)}")
    k = kill_rounds("10.0.2.77 81", 12)
    check("12 tasks ended while they waited in connect", k == 12, f"killed {k}")
    time.sleep(2)
    t = run("ps")
    check("none of them is left", not any(l.rstrip().endswith(" nettest") for l in t.splitlines()), t)
    t = run("nettest example.com")
    check("afterwards a new connection still works (no socket was lost, the stack is alive)", "HTTP/1." in t, t)
    t = ssh("echo still-$((6*7))")
    check("... and so does a login over ssh, and nothing crashed", "still-42" in t and b"EXCEPTION" not in out, t)
    for c in held:
        c.close()
    silent.close()

    if denied and have_socktest:
        copy = ssh_base("scp", "-P") + ["-O", os.path.join(build, "sysimg", "socktest.elf"), "root@127.0.0.1:/tmp/socktest"]
        subprocess.run(copy, env=ssh_env(), stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60)
        t = run("/tmp/socktest denied", 20)
        check("without the network permission every call is refused",
              len(re.findall(r"^\s+ok ", t, re.M)) == 4 and "FAIL" not in t, t)

    if shot:
        run("prefs Network &")
        time.sleep(4)
        t = qmp("screendump", filename=os.path.abspath(shot))
        check("screenshot of the Network pane", "error" not in t and os.path.exists(shot), t)
finally:
    qemu.kill()
    for name in os.listdir(work):
        os.unlink(os.path.join(work, name))
    os.rmdir(work)
print("FAILED" if failed else "all network tests passed")
sys.exit(1 if failed else 0)
