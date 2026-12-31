#!/usr/bin/env python3
"""The SDK tool must read its console connection while it types (sdk/meoapplib/target.py).

QEMU sends everything the guest prints to the connected client as well as to the log file. A client that
never reads fills the socket's buffer (a few hundred bytes on Linux, 8 KB on macOS), then QEMU blocks and the
whole guest stands still: the command seems to hang and the kernel reports the shell as stuck.

usage: tools/meoapp-console-test.py [build directory]      (default: build-sdk; the OS is built if missing)

The first part needs no QEMU. The second boots the OS and runs commands that print more than a buffer holds."""
import os
import socket
import sys
import tempfile
import threading

ROOT = os.path.dirname(os.path.dirname(os.path.realpath(__file__)))
os.environ["MEOAPP_BUILD"] = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, "build-sdk"))
sys.path.insert(0, os.path.join(ROOT, "sdk"))
from meoapplib import build, session  # noqa: E402
from meoapplib.errors import MeoError  # noqa: E402
from meoapplib.target import open_target  # noqa: E402

FLOOD = 20000       # bytes: more than the buffer of a Unix socket on every host
failed = 0


def check(name, ok, detail=""):
    global failed
    print(("ok   " if ok else "FAIL ") + name + ("" if ok or not detail else "\n     " + detail[-800:]), flush=True)
    failed += 0 if ok else 1


def host_test():
    """A stand-in for QEMU that writes one byte at a time, as the emulated UART does."""
    with tempfile.TemporaryDirectory(prefix="con-") as d:
        path = os.path.join(d, "console.sock")
        with socket.socket(socket.AF_UNIX) as server:
            server.bind(path)
            server.listen(1)
            sent = 0

            def guest():
                nonlocal sent
                peer = server.accept()[0]
                with peer:
                    peer.settimeout(5)
                    try:
                        while sent < FLOOD:
                            sent += peer.send(b"x")
                    except OSError:
                        pass

            thread = threading.Thread(target=guest)
            thread.start()
            with open_target({"console": path}).typing("help\r"):
                thread.join(30)
            thread.join()
    check("the console is read while the tool types", sent == FLOOD, "the writer blocked after %d bytes" % sent)


def guest_test():
    build.ensure_os()
    s = session.create("console-test")
    with open(s["disk"], "wb") as f:
        f.truncate(session.DISK_MB * 1024 * 1024)
    t = open_target(s)
    try:
        session.start(s)
        t.boot(180)
        for command, expect in (("cat /proc/tasks", "idle"), ("help", "useradd"), ("cat /proc/meminfo /proc/tasks", "idle")):
            try:
                out = t.shell(command)
                check("`%s` returns (%d bytes)" % (command, len(out)), expect in out, out)
            except MeoError as e:
                check("`%s` returns" % command, False, str(e))
                break
    finally:
        session.stop(s)


host_test()
guest_test()
print("FAILED: %d" % failed if failed else "all passed")
sys.exit(1 if failed else 0)
