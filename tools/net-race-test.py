#!/usr/bin/env python3
"""Races and endings in the network code, in QEMU (docs/network/network.md, "Ending a task that is using the network").

usage: tools/net-race-test.py [build directory]
       (default build directory: build-arm64; the test builds its image in <build directory>-tests with
       `make TESTS=1`, which adds user/tests/netrace.c and the command `sockrace`)

  a. an ssh session in which a pipeline and a background job write to the terminal at once: every byte arrives
  b. a process writes and exits at once: the other side receives all of it, no netclose task stays
  c. two tasks accept on one socket: one is ended while it waits, and the one that lost a connection can be
  d. with a task that never lets the system idle, close() ends the stream within 1 s while the process runs on
  e. the same when the process exits instead: the delay is reported (a known gap, docs/network/network.md)

Needs OpenSSH on this computer and free ports on 127.0.0.1 from NET_TEST_PORT (default 52240): ssh, the port of
`sockrace`, and one listener of the test."""
import os
import socket
import stat
import subprocess
import sys
import tempfile
import threading
import time

build = (sys.argv[1] if len(sys.argv) > 1 else "build-arm64").rstrip("/") + "-tests"
root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
made = subprocess.run(["nice", "make", "-C", root, "-j2", "BUILD=" + build, "TESTS=1"], capture_output=True, text=True)
if made.returncode:
    sys.exit("net-race-test: the build failed:\n" + (made.stdout + made.stderr)[-3000:])
build = build if os.path.isabs(build) else os.path.join(root, build)
ssh_port = int(os.environ.get("NET_TEST_PORT", "52240"))
race_port, sink_port = ssh_port + 1, ssh_port + 2
PASSWORD = "net-race-" + os.urandom(4).hex()

work = tempfile.mkdtemp(prefix="c3os-net-race-")
disk = os.path.join(work, "disk.img")
with open(disk, "wb") as f:
    f.truncate(64 << 20)
qemu = subprocess.Popen(
    ["qemu-system-aarch64", "-M", "virt,gic-version=2", "-cpu", "cortex-a57", "-smp", os.environ.get("QEMU_SMP", "2"), "-m", "128M",
     "-kernel", os.path.join(build, "c3os.elf"), "-device", "ramfb", "-device", "virtio-keyboard-device",
     "-device", "virtio-tablet-device", "-global", "virtio-mmio.force-legacy=false",
     "-drive", f"file={disk},if=none,format=raw,id=hd0", "-device", "virtio-blk-device,drive=hd0",
     "-netdev", f"user,id=n0,hostfwd=tcp:127.0.0.1:{ssh_port}-:22,hostfwd=tcp:127.0.0.1:{race_port}-:7001",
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
        if "root@meoos" in text and text.rstrip().endswith("#"):
            return text
        time.sleep(0.05)
    return out[start:].decode(errors="replace")


def tasks_named(*names):
    """The tasks of `ps` that have one of these names: {name: pid}."""
    found = {}
    for line in run("ps").splitlines():
        words = line.split()
        if words and words[-1] in names:
            found[words[-1]] = words[0]
    return found


def gone(names, seconds):
    end = time.time() + seconds
    while True:
        left = tasks_named(*names)
        if not left or time.time() > end:
            return not left
        time.sleep(0.3)


failed = 0


def check(name, ok, detail=""):
    global failed
    print(("ok   " if ok else "FAIL ") + name + (("\n     " + str(detail)[-600:].strip().replace("\n", "\n     ")) if not ok and detail else ""))
    sys.stdout.flush()
    failed += 0 if ok else 1


def ssh_run(program, port_option, rest):
    askpass = os.path.join(work, "askpass")
    with open(askpass, "w") as f:
        f.write("#!/bin/sh\necho '" + PASSWORD + "'\n")
    os.chmod(askpass, stat.S_IRWXU)
    env = dict(os.environ, SSH_ASKPASS=askpass, SSH_ASKPASS_REQUIRE="force", DISPLAY="none")
    p = subprocess.run([program, port_option, str(ssh_port), "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null",
                        "-o", "PreferredAuthentications=password", "-o", "PubkeyAuthentication=no", "-o", "LogLevel=ERROR"] + rest,
                       env=env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=120)
    return p.stdout


class Sink:
    """Takes one connection and notes what arrives, when the last byte came and when the stream ended."""

    def __init__(self):
        self.listener = socket.socket()
        self.listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.listener.bind(("127.0.0.1", sink_port))
        self.listener.listen(1)
        self.data, self.last, self.eof = bytearray(), None, None
        self.thread = threading.Thread(target=self.serve, daemon=True)
        self.thread.start()

    def serve(self):
        self.listener.settimeout(60)
        try:
            c = self.listener.accept()[0]
            c.settimeout(60)
            while True:
                piece = c.recv(65536)
                if not piece:
                    self.eof = time.time()
                    break
                self.data.extend(piece)
                self.last = time.time()
            c.close()
        except OSError:
            pass

    def finish(self, seconds):
        self.thread.join(seconds)
        self.listener.close()

    def complete(self, size):
        return bytes(self.data) == bytes(i % 251 for i in range(size))


def session_writes():
    lines = 4000
    for name, letter in (("q", b"Q"), ("z", b"Z")):
        with open(os.path.join(work, name), "wb") as f:
            f.write((letter * 49 + b"\n") * lines)
        ssh_run("scp", "-P", ["-O", os.path.join(work, name), "root@127.0.0.1:/tmp/" + name])
    for attempt in range(1, 4):
        text = ssh_run("ssh", "-p", ["root@127.0.0.1", "cat /tmp/q | cat | cat & cat /tmp/z | cat; sleep 8"])
        q, z = text.count(b"Q"), text.count(b"Z")
        check(f"a. pipeline and background job write at once, run {attempt}: {49 * lines} + {49 * lines} bytes",
              q == 49 * lines and z == 49 * lines, f"Q {q}, Z {z}")


def write_and_exit():
    size = 200000
    sink = Sink()
    t = run(f"netrace send 10.0.2.2 {sink_port} {size}", 30)
    sink.finish(30)
    check(f"b. write {size} bytes and exit: all of it arrives, then the end of the stream",
          sink.complete(size) and sink.eof is not None, f"{len(sink.data)} bytes, eof {sink.eof is not None}\n{t}")
    check("b. no netrace and no netclose task stays", gone(("netrace", "netclose"), 10), run("ps"))


def connect_to_race():
    try:
        with socket.create_connection(("127.0.0.1", race_port), timeout=10) as c:
            c.settimeout(10)
            return c.recv(64).decode(errors="replace")
    except OSError as e:
        return str(e)


def two_acceptors():
    names = ("accept-a", "accept-b")
    run("firewall allow from lan to 7001/tcp")      # a listener of no service needs a rule
    for case in ("one is ended while both wait", "the one that got no connection is ended"):
        start = len(out)
        send("sockrace 7001 &\r")
        wait_for("sockrace: listening", 10, start)
        time.sleep(1.5)
        both = tasks_named(*names)
        check(f"c. ({case}) two tasks wait in accept on one socket", len(both) == 2, f"{both}\n" + out[start:].decode(errors="replace"))
        if len(both) != 2:
            return
        if case.startswith("one"):
            run("kill " + both["accept-a"])
            check("c. a waiting acceptor ends within 2 s", gone(("accept-a",), 2), run("ps"))
            who = connect_to_race()
            check("c. ... and the other one takes the next connection", who == "accept-b", who)
        else:
            who = connect_to_race()
            check("c. a connection is taken by one of the two", who in names, who)
            other = names[1 - names.index(who)] if who in names else names[0]
            run("kill " + both[other])
            check("c. the one that got nothing ends within 2 s", gone((other,), 2), run("ps"))
        check("c. the command ends and its socket is closed", wait_for("sockrace: done", 10, start), out[start:].decode(errors="replace"))


def ending_while_busy(mode):
    size = 1000
    start = len(out)
    send("netrace spin 15 &\r")
    time.sleep(1)
    sink = Sink()
    send(f"netrace {mode} 10.0.2.2 {sink_port} {size}\r")
    sink.finish(40)
    delay = sink.eof - sink.last if sink.eof and sink.last else None
    what = f"{len(sink.data)} bytes, delay {delay}\n" + out[start:].decode(errors="replace")
    if mode == "close":
        check(f"d. busy system, close() by a process that runs on: end of stream within 1 s (took {delay if delay is None else round(delay, 2)} s)",
              sink.complete(size) and delay is not None and delay < 1.0, what)
    else:
        check("e. busy system, exit without close(): everything arrives and the stream ends", sink.complete(size) and delay is not None, what)
        print(f"     e. delay of the end of the stream: {delay if delay is None else round(delay, 2)} s (the spinner runs 15 s)")
    gone(("netrace", "netclose"), 30)
    run("")


try:
    check("boot", wait_for("login:", 30), out.decode(errors="replace")[-400:])
    wait_for("[gui]", 10)
    send("root\r")
    check("login", wait_for("root@meoos", 10))
    for _ in range(20):
        if "10.0.2.15" in run("ifconfig"):
            break
        time.sleep(0.5)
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
    run("service enable sshd; service start sshd")          # off by default
    session_writes()
    write_and_exit()
    two_acceptors()
    ending_while_busy("close")
    ending_while_busy("send")
    check("nothing crashed", b"EXCEPTION" not in out, out.decode(errors="replace")[-600:])
finally:
    qemu.kill()
    qemu.wait()
    for name in os.listdir(work):
        os.unlink(os.path.join(work, name))
    os.rmdir(work)
print("FAILED" if failed else "all network race tests passed")
sys.exit(1 if failed else 0)
