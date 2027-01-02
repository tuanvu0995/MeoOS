#!/usr/bin/env python3
"""QEMU test of the permission sandbox with real processes (docs/security/sandbox-design.md).

usage: tools/sandbox-qemu-test.py [build directory]     (default: build-arm64, or build-amd64)

ARCH=amd64 in the environment tests the amd64 build on QEMU's "q35" machine.

Builds a test image of its own in <build directory>-sandbox-test (make SANDBOX_DEMO=1), boots it without a
display and drives the serial console. The probe is the Sandbox Demo program, which only the test image
contains: the copy in the system image is a system app, the copy installed as "demo" is a sandboxed app. Without a display
nobody can be asked, so an undecided permission is refused: exactly what must happen behind a locked screen.

Checked: a sandboxed app is refused without a grant and allowed with one, a system app is never refused, the
folder permissions are separate, the grant store, the programs, the keychain vault and the data of other apps
and other users stay closed whatever was granted, launching is limited to programs, grants survive a reboot and a
damaged grant file is ignored, uninstalling forgets the grants and purging removes the data of every user,
an installed app with the id "system" cannot pass for the system in the notifications, and an app that restricts
itself reads what it had open and nothing else (the whole level: tools/restrict-qemu-test.py)."""
import os
import re
import struct
import subprocess
import sys
import threading
import time
import hostsdk  # noqa: F401  (SDKROOT on macOS)

amd64 = os.environ.get("ARCH") == "amd64"
pkg_arch = "x86_64" if amd64 else "aarch64"
libdir = "/lib/x86_64-linux-gnu" if amd64 else "/lib/aarch64-linux-gnu"
build = (sys.argv[1] if len(sys.argv) > 1 else "build-amd64" if amd64 else "build-arm64").rstrip("/") + "-sandbox-test"
root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
image = os.environ.get("C3_TEST_IMAGE")      # the image of a test round (tools/test-round.py): nothing to build
if image:
    build = image
made = None if image else subprocess.run(["make", "-C", root, "BUILD=" + build, "SANDBOX_DEMO=1"]
                                         + (["SOC=qemu-pc"] if amd64 else []), capture_output=True, text=True)
if made and made.returncode:
    print(made.stdout[-2000:] + made.stderr[-2000:])
    sys.exit("sandbox: cannot build the test image")
build = os.path.join(root, build) if not os.path.isabs(build) else build
disk = os.path.join(build, "disk-sandbox.img")
log = os.path.join(build, "sandbox-test.log")
with open(disk, "wb") as f:
    f.truncate(64 << 20)
open(log, "wb").close()
failed = 0
qemu = None
out = bytearray()


def boot(display=False):
    global qemu, out
    out = bytearray()
    bus = "pci" if amd64 else "device"      # virtio-*-pci on the PC, virtio-mmio on "virt"
    screen = ["-device", "ramfb", "-device", "virtio-keyboard-" + bus, "-device", "virtio-tablet-" + bus] if display else []
    drive = ["-drive", f"file={disk},if=none,format=raw,id=hd0", "-device", f"virtio-blk-{bus},drive=hd0"]
    if amd64:
        machine = ["qemu-system-x86_64", "-M", "q35", "-cpu", "max", "-smp", os.environ.get("QEMU_SMP", "1"), "-m", "2G",
                   "-kernel", os.path.join(build, "c3os.bin"), "-vga", "none", *screen, *drive,
                   "-device", "virtio-rng-pci", "-nic", "none"]
    else:
        machine = ["qemu-system-aarch64", "-M", "virt,gic-version=2", "-cpu", "cortex-a57", "-smp", os.environ.get("QEMU_SMP", "2"),
                   "-m", "128M", "-kernel", os.path.join(build, "c3os.elf"), *screen,
                   "-global", "virtio-mmio.force-legacy=false", *drive]
    qemu = subprocess.Popen(
        [*machine, "-display", "none", "-serial", "stdio", "-monitor", "none"],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    proc, buf = qemu, out

    def reader():
        while True:
            data = proc.stdout.read1(4096)
            if not data:
                break
            buf.extend(data)
            with open(log, "ab") as f:
                f.write(data)

    threading.Thread(target=reader, daemon=True).start()
    ok = wait_for("login:", 40)
    time.sleep(0.5)
    run("root")
    return ok


def shutdown():
    time.sleep(2)                       # settings are written about 0.5 s after a change; there is no sync command
    qemu.kill()
    qemu.wait()


def wait_for(text, seconds):
    end = time.time() + seconds
    while time.time() < end:
        if text.encode() in out:
            return True
        time.sleep(0.05)
    return False


def run(cmd, seconds=20):
    """Type a command and return what it printed up to the next prompt."""
    start = len(out)
    qemu.stdin.write((cmd + "\r").encode())
    qemu.stdin.flush()
    end = time.time() + seconds
    while time.time() < end:
        text = out[start:].decode(errors="replace")
        if "@meoos" in text and text.rstrip().endswith(("#", "$")):
            return text.replace("\r", "")
        time.sleep(0.05)
    return out[start:].decode(errors="replace").replace("\r", "")


def status(cmd):
    """Exit status of a command, and its output."""
    text = run(cmd + "; echo RC=$?")
    m = re.search(r"^RC=(\d+)", text, re.M)
    return (int(m.group(1)) if m else -1), text


def check(name, ok, detail=""):
    global failed
    print(("ok   " if ok else "FAIL ") + name + (("\n     " + detail.strip().replace("\n", "\n     ")) if not ok and detail else ""))
    failed += 0 if ok else 1


def expect(name, cmd, want):
    rc, text = status(cmd)
    check(name, rc == want, text)


try:
    check("boot", boot(), out.decode(errors="replace")[-400:])
    run("mkdir /root/Documents /root/Downloads /root/Desktop /data /data/keyapp")
    run("echo doc > /root/Documents/doc.txt; echo dl > /root/Downloads/dl.txt; echo desk > /root/Desktop/d.txt")
    run("echo other > /root/other.txt; echo vault > /data/keyapp/v; echo public > /var/readme.txt")
    expect("install a sandboxed copy of the demo", 'sandbox install sandboxdemo demo Sandbox Demo', 0)
    text = run("sandbox list")
    check("app table: system apps and the installed app",
          re.search(r"^prefs .*system app: always allowed", text, re.M) is not None and
          re.search(r"^demo +Sandbox Demo +documents=ask disk=ask network=ask clipboard=ask launch=ask settings=ask notifications=ask downloads=ask net-listen=ask", text, re.M) is not None, text)

    # identity
    text = run("sandboxdemo whoami")
    check("the copy in the system image is a system app", "sandboxed=false" in text, text)
    text = run("demo whoami")
    check("the installed copy is sandboxed, with a data folder per user",
          "sandboxed=true home=/root own=/root/.appdata/demo" in text, text)

    # a system app is never blocked
    expect("system app reads any file", "sandboxdemo read /etc/passwd", 0)
    expect("system app reads the user's Documents", "sandboxdemo read /root/Documents/doc.txt", 0)

    # denied without a grant
    expect("full disk denied without a grant", "demo read /etc/passwd", 1)
    expect("Documents denied without a grant", "demo read /root/Documents/doc.txt", 1)
    expect("Downloads denied without a grant", "demo read /root/Downloads/dl.txt", 1)
    expect("the rest of the home folder denied", "demo read /root/other.txt", 1)
    expect("own data folder writable", "demo write /root/.appdata/demo/own.txt", 0)
    expect("own data folder readable", "demo read /root/.appdata/demo/own.txt", 0)
    expect("own program readable", "demo read /data/apps/demo/app.elf", 0)
    expect("/proc readable", "demo read /proc/version", 0)
    expect("clipboard denied without a grant", "demo clip", 1)
    expect("launch denied without a grant", "demo launch counter", 1)
    expect("settings denied without a grant", "demo set ui.dark", 1)
    expect("cannot end other tasks", "demo kill 1", 1)
    expect("cannot read another app's standing", "demo query demo documents", 1)
    text = run("demo status documents; demo status desktop")
    check("own standing: ask, and denied outside the manifest", "ask" in text and "denied" in text, text)
    check("denials are logged once with the path", "[sandbox] demo: documents denied (/root/Documents/doc.txt)" in run("dmesg | grep sandbox"))

    # the folders above its own ones: stat() tells that they are folders, and nothing else is possible with them
    run("mkdir /root/.appdata/elsewhere")
    for path in ("/", "/root", "/root/.appdata", "/data", "/data/apps"):
        text = run("demo stat " + path)
        check("stat %s, above its own folders" % path,
              "stat 0 access -13 dir=true nlink=1 size=0 mtime=0" in text, text)
        expect("but no listing of " + path, "demo list " + path, 1)
    for path in ("/root/other.txt", "/root/nothing", "/root/Documents", "/root/.appdata/elsewhere",
                 "/root/.appdata/nothing", "/data/keyapp", "/data/keyapp/nothing", "/etc",
                 "/root/nothing/..", "/root/Documents/.."):
        text = run("demo stat " + path)
        check("stat stays refused: " + path, "stat -13 access -13" in text, text)

    # allowed after the grant, one folder at a time
    expect("grant Documents", "sandbox allow demo documents", 0)
    expect("Documents allowed after the grant", "demo read /root/Documents/doc.txt", 0)
    expect("Documents writable after the grant", "demo write /root/Documents/new.txt", 0)
    expect("Documents does not open Downloads", "demo read /root/Downloads/dl.txt", 1)
    expect("Documents does not open the home folder", "demo read /root/other.txt", 1)
    expect("Documents does not open the disk", "demo read /etc/passwd", 1)
    expect("grant Downloads", "sandbox allow demo downloads", 0)
    expect("Downloads allowed after the grant", "demo read /root/Downloads/dl.txt", 0)
    expect("Desktop is not in the manifest: not grantable", "sandbox allow demo desktop", 1)
    expect("Desktop stays closed", "demo read /root/Desktop/d.txt", 1)
    text = run("sandboxdemo query demo documents; sandboxdemo query demo clipboard; sandboxdemo query nosuch documents")
    check("a system app reads another app's standing", re.search(r"allowed\s+ask\s+denied", text) is not None, text)
    expect("grant the clipboard", "sandbox allow demo clipboard", 0)
    # (reading the clipboard itself needs the display server, which this test does not start)
    expect("clipboard allowed after the grant", "demo status clipboard", 0)
    # settings: with the permission, only the keys that are about looks and sound
    run("settings set ui.wallpaper 3; settings set privacy.remote_dev 1")
    expect("grant settings", "sandbox allow demo settings", 0)
    expect("changes a look-and-feel setting", "demo set ui.dark", 0)
    check("the change arrived", run("settings get ui.dark").split("\n")[1].strip() == "1")
    expect("cannot set the command run at sign-in", "demo setstr session.autostart evil", 1)
    check("no such setting was made", "evil" not in run("settings get session.autostart"))
    expect("cannot change the remote development switch", "demo set privacy.remote_dev", 1)
    check("the remote development switch is untouched", run("settings get privacy.remote_dev").split("\n")[1].strip() == "1")
    expect("cannot change do-not-disturb", "demo set notify.dnd", 1)
    expect("cannot change its own notification mute", "demo set notify.mute:demo", 1)
    check("cannot read a closed setting", run("demo get privacy.remote_dev").split("\n")[1].strip() == "-1")
    run("demo resetsettings")
    check("an app cannot reset all settings", run("settings get ui.wallpaper").split("\n")[1].strip() == "3")
    run("settings set ui.dark 0")

    # the root shell's settings command is not an app: every key keeps working there
    run("settings set session.autostart sbx-test-cmd; settings set session.last_user ann")
    check("root's shell still sets the session keys", "sbx-test-cmd" in run("settings get session.autostart") and "ann" in run("settings get session.last_user"))
    check("an app still cannot read them", run("demo get session.last_user").split("\n")[1].strip() == "-1")
    run("settings set session.autostart none")

    # sockets: the network permission is enough for a client; whatever lets others reach the program needs net-listen
    # a raw socket is never a third-party app's, so it is refused before the network is even looked at
    # (with a window it would be asked about): the log names net-listen only
    # holding net-listen does not help: the refusal still comes before any question about the network
    expect("grant incoming connections first", "sandbox allow demo net-listen", 0)
    expect("no raw socket although net-listen is allowed", "demo net raw", 1)
    text = run("dmesg | grep sandbox")
    check("and it asks nothing about the network either", "demo: net-listen denied" in text and "demo: network denied" not in text, text[-600:])
    expect("forget that answer", "sandbox ask demo net-listen", 0)
    expect("no raw socket while the network is undecided", "demo net raw", 1)
    text = run("dmesg | grep sandbox")
    check("and no question about the network comes first", "demo: net-listen denied" in text and "demo: network denied" not in text, text[-600:])
    expect("no socket without the network grant", "demo net tcp", 1)
    expect("local sockets need no permission", "demo net local", 0)
    expect("grant the network", "sandbox allow demo network", 0)
    expect("a stream socket binds a chosen port", "demo net tcp 4000", 0)
    expect("a datagram socket binds any free port", "demo net udp", 0)
    for name, op in (("listen", "listen 4001"), ("accept", "accept"), ("a datagram bind to a chosen port", "udp 4002"),
                     ("a raw socket", "raw")):
        rc, text = status("demo net " + op)
        check("a third-party app is refused " + name, rc == 1 and "Permission denied" in text, text)
    expect("incoming connections can be granted to a third-party app", "sandbox allow demo net-listen", 0)
    for name, op in (("a port nobody opened", "listen 4001"), ("the port of a service", "listen 22"),
                     ("a datagram bind to a port nobody opened", "udp 4002")):
        rc, text = status("demo net " + op)
        check("the permission alone does not let it have " + name, rc == 1 and "Permission denied" in text, text)
    rc, text = status("demo net raw")
    check("but a raw socket stays refused: it hears everybody", rc == 1 and "Permission denied" in text, text)
    expect("revoke incoming connections", "sandbox deny demo net-listen", 0)
    expect("and it listens no more", "demo net listen 4005", 1)
    for name, op in (("listen", "listen 4003"), ("a datagram bind to a chosen port", "udp 4004"), ("a raw socket", "raw")):
        expect("a system app is allowed " + name, "sandboxdemo net " + op, 0)

    # notifications, the system log and the mute switch (system calls of the process work)
    expect("no notification without the grant", "demo notify sbx-hello-one", 1)
    check("a refused notification leaves no history entry", "sbx-hello-one" not in run("notify list"))
    expect("grant notifications", "sandbox allow demo notifications", 0)
    expect("notification allowed after the grant", "demo notify sbx-hello-two", 0)
    check("the notification is in the history under the app's id", re.search(r"demo.*sbx-hello-two|sbx-hello-two.*demo", run("notify list")) is not None, run("notify list"))
    expect("notification from the same app started by its file path", "/data/apps/demo/app.elf notify sbx-hello-three", 0)
    text = run("notify list")
    check("it is filed under the app id, not the file name", re.search(r"demo.*sbx-hello-three|sbx-hello-three.*demo", text) is not None and "app.elf" not in text, text)
    run("demo log 3")
    text = run("dmesg | grep burst")
    check("log lines carry the app id", text.count("[demo] burst") == 3, text)
    run("demo log 100", 30)
    text = run("dmesg | grep demo")
    check("the system log is rate limited for apps", 30 <= text.count("[demo] burst") - 3 <= 60 and "log lines dropped" in text, text[-600:])
    run("notify mute counter; notify mute app:demo")
    expect("an app learns its own mute state", "demo muted app:demo", 0)
    expect("an app does not learn another app's mute state", "demo muted counter", 1)
    run("notify unmute counter; notify unmute app:demo")

    expect("grant launching", "sandbox allow demo launch", 0)
    expect("launches a program by name", "demo launch counter", 0)
    expect("does not launch a program with an argument", "demo launch counter /etc/passwd", 1)
    expect("does not launch a program with any argument", "demo launch counter x", 1)
    expect("does not launch the settings command by its bare name", "demo launch settings", 1)
    expect("does not launch the sandbox command by its bare name", "demo launch sandbox", 1)
    expect("does not launch a user command by its bare name", "demo launch useradd", 1)
    expect("does not launch a built-in command", "demo launch rm /root/other.txt", 1)
    expect("does not launch a command line", 'demo launch "counter; rm /root/other.txt"', 1)
    expect("does not launch a path", "demo launch /data/apps/demo/app.elf", 1)
    expect("does not launch a system program by its path", "demo launch /system/apps/counter", 1)
    expect("may not start a program with pipes (C3_spawn is for system apps)", "demo spawn", 1)
    expect("the file is still there", "sandboxdemo read /root/other.txt", 0)

    # an id of 31 characters, the longest a package may have
    long_id = "abcdefghij-abcdefghij-123456789"
    expect("install an app with a 31 character id", "sandbox install sandboxdemo %s Long Id" % long_id, 0)
    text = run(long_id + " whoami")
    check("it is sandboxed, with its own data folder", "sandboxed=true home=/root own=/root/.appdata/" + long_id in text, text)
    check("it is in the app table", re.search(r"^%s .*documents=ask" % long_id, run("sandbox list"), re.M) is not None)
    expect("denied without a grant", long_id + " read /root/Documents/doc.txt", 1)
    expect("a permission can be granted to it", "sandbox allow %s documents" % long_id, 0)
    expect("and works", long_id + " read /root/Documents/doc.txt", 0)

    # the system's libraries: read by every app, without a permission; written by none
    run("mkdir /lib %s /usr /usr/lib /usr/lib/open" % libdir)
    for name in (libdir + "/libc.so.6", "/usr/lib/ok.so", "/usr/lib/users.so", "/usr/lib/world.so",
                 "/usr/lib/open/in.so", "/etc/ld.so.cache"):
        run("echo lib > " + name)
    # who is told of whom: an app learns of its own processes only
    def lines(cmd, pattern):
        return re.findall(pattern, run(cmd), re.M)

    proc_line = r"^\d+ (?:\d+ ){9}\d+ [01] [01] \S+ (\S+) (/.*)$"       # APP_ID, EXE
    task_line = r"^(\d+) \d+ \d+ \d+ \d+ \d+ .+ [01] \d+ \d+$"            # PID
    expect("install a second sandboxed app", 'sandbox install sandboxdemo peer Peer', 0)
    run("cp /data/apps/demo/app.elf /root/loose")
    run("peer hold /root/.appdata/peer/h &")
    run("sandboxdemo hold /tmp/h &")
    mine = lines("demo show /proc/procs", proc_line)
    check("an app is listed its own process only", [a for a, _ in mine] == ["demo"], repr(mine))
    everyone = [a for a, _ in lines("sandboxdemo show /proc/procs", proc_line)]
    check("a system program is listed every process", {"peer", "sandboxdemo"} <= set(everyone), repr(everyone))
    loose = [a for a, _ in lines("/root/loose show /proc/procs", proc_line)]
    check("a program run by its path is listed every process", {"peer", "sandboxdemo"} <= set(loose), repr(loose))
    pids = lines("demo show /proc/tasks", task_line)
    check("an app is listed its own task only", len(pids) == 1, repr(pids))
    pids = lines("sandboxdemo show /proc/tasks", task_line)
    check("a system program is listed every task", len(pids) > 3, repr(pids))
    check("an app gets no crash record", "crash" not in run("demo show /proc/reset").split("reset", 1)[1])
    check("the shell still has the crash record", "crash: " in run("cat /proc/reset"))
    time.sleep(4)                       # the two programs end by themselves

    run("useradd ann")
    run("chown ann /usr/lib/users.so")
    run("chmod 666 /usr/lib/world.so")
    run("chmod 777 /usr/lib/open")
    for name in (libdir + "/libc.so.6", "/usr/lib/ok.so", "/etc/ld.so.cache"):
        expect("an app reads " + name, "demo read " + name, 0)
    expect("an app lists /usr/lib", "demo list /usr/lib", 0)
    for name in (libdir + "/none.so", "/usr/lib/none.so", "/etc/ld.so.conf"):
        text = run("demo read " + name)
        check("a missing " + name + " is just missing", "No such file" in text, text)
    expect("a library cannot be written", "demo write /usr/lib/ok.so", 1)
    expect("no library can be created", "demo write /usr/lib/new.so", 1)
    expect("the loader cache cannot be written", "demo write /etc/ld.so.cache", 1)
    check("the library is unchanged", run("cat /usr/lib/ok.so").split("\n")[1].strip() == "lib")
    expect("a user's file there is not the system's", "demo read /usr/lib/users.so", 1)
    expect("a file everybody may write there is not", "demo read /usr/lib/world.so", 1)
    expect("nor a file in a folder everybody may write", "demo read /usr/lib/open/in.so", 1)
    expect("the accounts stay closed", "demo read /etc/passwd", 1)

    # app data of another user and of another app
    run("mkdir /home/ann/.appdata /home/ann/.appdata/demo; echo hers > /home/ann/.appdata/demo/secret.txt")
    run("mkdir /root/.appdata/other; echo theirs > /root/.appdata/other/x")
    expect("another app's data is closed", "demo read /root/.appdata/other/x", 1)
    expect("the app data folders cannot be listed", "demo list /root/.appdata", 1)
    expect("another user's app data is closed", "demo read /home/ann/.appdata/demo/secret.txt", 1)
    expect("another user's app data cannot be written", "demo write /home/ann/.appdata/demo/x", 1)

    # grants are per user: what root allowed is not allowed for ann
    run("mkdir /home/ann/Documents; echo hers > /home/ann/Documents/a.txt; chown ann /home/ann/Documents /home/ann/Documents/a.txt")
    run("su ann")
    text = run("demo whoami")
    check("the app runs as the other user, with her own data folder", "home=/home/ann own=/home/ann/.appdata/demo" in text, text)
    text = run("demo status documents")
    check("another user's grant does not count: still not asked", "ask" in text, text)
    expect("the other user's Documents stay closed to the app", "demo read /home/ann/Documents/a.txt", 1)
    expect("a user cannot grant from the shell", "sandbox allow demo documents", 1)
    run("exit")
    expect("root grants for the other user", "sandbox allow demo documents ann", 0)
    text = run("sandbox list ann")
    check("the other user's grants are listed separately", re.search(r"^demo .*documents=allow disk=ask network=ask clipboard=ask", text, re.M) is not None, text)
    run("su ann")
    expect("allowed for her after her own grant", "demo read /home/ann/Documents/a.txt", 0)
    run("exit")
    expect("revoke for the other user", "sandbox deny demo documents ann", 0)
    expect("root's grant is untouched", "demo read /root/Documents/doc.txt", 0)

    # one answer taken back, and everything of one user reset
    expect("grant again for the other user", "sandbox allow demo documents ann", 0)
    expect("take one answer back", "sandbox ask demo documents ann", 0)
    text = run("sandbox list ann")
    check("that permission is 'ask' again for her", re.search(r"^demo .*documents=ask", text, re.M) is not None, text)
    run("sandbox allow demo documents ann; sandbox allow demo clipboard ann")
    expect("reset all answers of one user", "sandbox reset-all ann", 0)
    text = run("sandbox list ann")
    check("all her answers are gone", re.search(r"^demo .*documents=ask disk=ask network=ask clipboard=ask", text, re.M) is not None, text)
    expect("root's answers are untouched by her reset", "demo read /root/Documents/doc.txt", 0)

    # an upgrade keeps the grants, except for permissions the new program no longer declares
    expect("upgrade with the same program", "sandbox install sandboxdemo demo Sandbox Demo", 0)
    expect("grants are kept across an upgrade", "demo read /root/Documents/doc.txt", 0)

    # full disk, and what stays closed anyway
    expect("grant full disk", "sandbox allow demo disk", 0)
    expect("full disk allowed after the grant", "demo read /var/readme.txt", 0)
    expect("full disk writes in the home folder", "demo write /root/notes.txt", 0)
    expect("accounts closed even with full disk", "demo read /etc/passwd", 1)
    expect("password hashes closed even with full disk", "demo read /etc/shadow", 1)
    expect("stored settings closed even with full disk", "demo read /etc/settings.conf", 1)
    expect("stored settings cannot be written", "demo write /etc/settings.conf", 1)
    expect("/etc cannot be listed", "demo list /etc", 1)
    expect("no writing outside the home folder", "demo write /var/readme.txt", 1)
    expect("no new files in system folders", "demo write /data/x.txt", 1)
    run("mkdir /root/.ssh; echo key > /root/.ssh/authorized_keys")
    expect("~/.ssh cannot be listed", "demo list /root/.ssh", 1)
    expect("accounts cannot be written", "demo write /etc/passwd", 1)
    expect("SSH keys closed even with full disk", "demo read /root/.ssh/authorized_keys", 1)
    expect("SSH keys cannot be written", "demo write /root/.ssh/authorized_keys", 1)
    expect("full disk covers Desktop", "demo read /root/Desktop/d.txt", 0)
    expect("another app's data closed even with full disk", "demo read /root/.appdata/other/x", 1)
    expect("another user's app data closed even with full disk", "demo read /home/ann/.appdata/demo/secret.txt", 1)
    run("mkdir /root/.trash /root/.trash/files; echo old > /root/.trash/files/gone.txt")
    expect("the Trash is closed even with full disk", "demo read /root/.trash/files/gone.txt", 1)
    expect("the Trash cannot be listed", "demo list /root/.trash/files", 1)
    expect("the Trash cannot be written", "demo write /root/.trash/files/new.txt", 1)
    expect("grant store closed even with full disk", "demo read /etc/sandbox.db", 1)
    expect("grant store cannot be written", "demo write /etc/sandbox.db", 1)
    expect("keychain vault closed even with full disk", "demo read /data/keyapp/v", 1)
    expect("keychain vault cannot be listed", "demo list /data/keyapp", 1)
    expect("programs cannot be changed even with full disk", "demo write /data/apps/demo/app.elf", 1)
    expect("no new program folder", "demo write /data/apps/evil", 1)
    expect("revoke full disk", "sandbox deny demo disk", 0)
    expect("revoking takes effect at once", "demo read /etc/passwd", 1)

    # an app that restricts itself (C3_sbx_restrict), through meokit: the same for a system app and a sandboxed one
    for who in ("sandboxdemo", "demo"):
        expect(who + " restricts itself and reads what it had opened", who + " restrict /root/Documents/doc.txt", 0)
    check("after which neither could open it again", run("dmesg | grep 'restricted: read'").count("opening again refused") == 2)

    # a loose program: sandboxed, known only while it runs
    run("cp /data/apps/demo/app.elf /root/tool")
    text = run("/root/tool whoami")
    check("a program run by its path is sandboxed", "sandboxed=true" in text and "own=/root/.appdata/file-" in text, text)
    expect("a loose program gets no grants of the app it was copied from", "/root/tool read /root/Documents/doc.txt", 1)
    check("a loose program without decisions leaves no record", "file-" not in run("sandbox list"))

    # second names of a file (docs/security/sandbox-design.md): neither an installed app nor a program run by its path can
    # keep one of a document after the permission is gone
    def result(name, cmd, want):
        text = run(cmd)
        check(name, "result %d" % want in text, text)
    loose_own = re.search(r"own=(\S+)", run("/root/tool whoami")).group(1)
    run("/root/tool hold %s/h &" % loose_own)                   # a loose program is known only while it runs
    expect("grant Documents to the program run by its path", "sandbox allow %s documents" % loose_own.split("/")[-1], 0)
    for who, own in (("demo", "/root/.appdata/demo"), ("/root/tool", loose_own)):
        doc, mine = "/root/Documents/%s.txt" % own.split("/")[-1], own + "/mine"
        run("echo secret > " + doc)
        result(who + " cannot move a document into its folder", "%s move %s %s/x" % (who, doc, own), -18)
        result(who + " cannot link a document into its folder", "%s link %s %s/x" % (who, doc, own), -1)
        result(who + " cannot link between granted folders", "%s link %s %s.lnk" % (who, doc, doc), -1)
        expect(who + " writes a file of its own", "%s write %s" % (who, mine), 0)
        result(who + " links inside its folder", "%s link %s %s.2" % (who, mine, mine), 0)
        result(who + " cannot take a linked file out", "%s move %s %s.out" % (who, mine, doc), -18)
        run("mkdir %s/sub" % own)
        result(who + " cannot take a folder out", "%s move %s/sub %s.dir" % (who, own, doc), -18)
        result(who + " cannot move its folder itself", "%s move %s %s.all" % (who, own, doc), -18)
        expect("remove the second name", "rm %s.2" % mine, 0)
        result(who + " takes a file with one name out", "%s move %s %s.out" % (who, mine, doc), 0)

    # the Vulkan loader's driver list: read by a program that may use the GPU (the demo declares it), installed or
    # run by its path, and by nobody else
    icd = "/usr/share/vulkan/icd.d"
    run("mkdir /usr/share /usr/share/vulkan " + icd)
    run("echo driver > %s/x.json; echo other > /usr/share/vulkan/other" % icd)
    for who in ("demo", "/root/tool"):
        expect(who + " reads a graphics driver description", "%s read %s/x.json" % (who, icd), 0)
        expect(who + " lists them", "%s list %s" % (who, icd), 0)
        expect(who + " reads nothing beside them", who + " read /usr/share/vulkan/other", 1)
        expect(who + " cannot change them", "%s write %s/x.json" % (who, icd), 1)
    expect("switch the GPU off for the app", "sandbox deny demo gpu", 0)
    expect("without it the driver list is closed", "demo read %s/x.json" % icd, 1)
    expect("switch it on again", "sandbox allow demo gpu", 0)
    expect("a restricted program reads what it had opened", "demo restrict %s/x.json" % icd, 0)
    check("and cannot open it again", run("dmesg | grep 'restricted: read'").count("opening again refused") == 3)

    # an ordinary user changes a setting, and it is kept across a reboot
    run("su ann")
    run("settings set ui.accent 4")
    run("exit")
    check("an ordinary user can change a setting", run("settings get ui.accent").split("\n")[1].strip() == "4")

    # reboot: grants are kept
    shutdown()
    check("reboot", boot())
    check("the user's setting survived the reboot", run("settings get ui.accent").split("\n")[1].strip() == "4")
    expect("grant survives a reboot (allowed)", "demo read /root/Documents/doc.txt", 0)
    expect("revocation survives a reboot (denied)", "demo read /etc/passwd", 1)
    expect("the grant of the long id survives a reboot", long_id + " read /root/Documents/doc.txt", 0)

    # uninstall and purge
    run("mkdir /home/ann/.appdata/other; echo keep > /home/ann/.appdata/other/keep.txt")
    expect("purge refuses a path as id", "sandbox purge ../ann", 1)
    expect("purge refuses an empty-looking id", "sandbox purge .", 1)
    expect("purge", "sandbox purge demo", 0)
    expect("purge removed root's app data", "ls /root/.appdata/demo", 1)
    expect("purge removed the other user's app data", "ls /home/ann/.appdata/demo", 1)
    expect("purge left other apps' data", "cat /home/ann/.appdata/other/keep.txt", 0)
    expect("purge left the user's files", "cat /root/Documents/doc.txt", 0)
    run("sandbox forget demo")
    text = run("sandbox list")
    check("uninstall forgets the grants", re.search(r"^demo ", text, re.M) is None, text)

    # an upgrade to a program that declares nothing drops the grants
    run('sandbox install sandboxdemo demo Sandbox Demo')
    run("sandbox allow demo documents")
    expect("upgrade to a program without a manifest", "sandbox install counter demo Counter", 0)
    text = run("sandbox list")
    check("grants for permissions the new program does not declare are dropped", re.search(r"^demo .*\(asks for nothing\)", text, re.M) is not None, text)
    run("sandbox forget demo")

    # notifications: an installed app with the id "system" is not the system (docs/ui/notifications.md, "Identity")
    def listed(who, title):
        return re.search(rf"^{who} +info +{title}\s*$", run("notify list"), re.M) is not None

    def new_rate_window():                      # 3 posts per poster in 5 seconds
        time.sleep(5.2)

    expect('install an app with the id "system"', "sandbox install notifydemo system Not The System", 0)
    run("notify clear")
    text = run("system early")
    check("without the permission, notify() answers Denied", "notifydemo: Err(Denied)" in text, text)
    text = run("notify list")
    check("and the refused post leaves no history entry", "early" not in text, text)
    expect("grant notifications", "sandbox allow system notifications", 0)
    new_rate_window()
    text = run("system fromapp; notify as system fromsystem")
    check("both post", "Ok(())" in text and "notify: sent" in text, text)
    check("the app's notification is filed as an app's", listed("app:system", "fromapp") and not listed("system", "fromapp"), run("notify list"))
    check("the system's notification is filed as the system's", listed("system", "fromsystem") and not listed("app:system", "fromsystem"), run("notify list"))
    new_rate_window()
    text = run("system r1; system r2; system r3; system r4; notify as system stillheard")
    check("the app's rate limit does not silence the system", "RateLimited" in text and "notify: sent" in text, text)

    new_rate_window()
    expect("mute the app", "notify mute app:system", 0)
    text = run("system quiet; notify as system loud")
    check("muting the app does not mute the system", "Err(Muted)" in text and "notify: sent" in text and listed("system", "loud"), text)
    check("the app learns its own mute state", "muted: true" in run("system --muted"))
    check("the system's mute state is another one", "muted: false" in run("notifydemo --muted system"))
    expect("unmute the app", "notify unmute app:system", 0)

    new_rate_window()
    run("settings set notify.mute.system 1")    # the key as earlier versions saved it
    text = run("notify as system silenced; system heard")
    check("a saved mute of the system still works and does not mute the app",
          "notify: muted" in text and "Ok(())" in text and listed("app:system", "heard"), text)
    check("the app asking about itself does not get the system's state", "muted: false" in run("system --muted"))
    check("a system app sees the system's state", "muted: true" in run("notifydemo --muted system"))
    check("the app is refused the system's state", "muted: false" in run("system --muted system"))
    run("settings set notify.mute.system 0; notify clear; sandbox forget system")

    # a damaged grant file is ignored as a whole
    run('sandbox install sandboxdemo demo Sandbox Demo')
    text = run("sandbox list")
    check("a reinstalled app starts without grants", re.search(r"^demo .*documents=ask", text, re.M) is not None, text)
    run("sandbox allow demo documents")
    run("echo garbage >> /etc/sandbox.db")
    shutdown()
    check("reboot with a damaged grant file", boot())
    expect("a damaged grant file means deny", "demo read /root/Documents/doc.txt", 1)
    check("the damage is reported", "sandbox.db is damaged" in run("dmesg | grep sandbox"))
    text = out.decode(errors="replace")
    check("no crash", "EXCEPTION" not in text and "panic" not in text)

    # with a display: the first-use prompt (nobody clicks; the prompt app itself is what is tested)
    def pid_of(app):
        m = re.search(r"^\s*(\d+) .* " + app + r" /", run("cat /proc/procs"), re.M)
        return m.group(1) if m else None

    def serial_of(pid):
        """The serial of the task with this PID (/proc/tasks, last column): a PID is used again, a serial is not."""
        m = re.search(r"^" + str(pid) + r" .* (\d+)$", run("cat /proc/tasks"), re.M)
        return m.group(1) if m else None

    def wait_pid(app, present, seconds):
        end = time.time() + seconds
        while time.time() < end:
            if (pid_of(app) is not None) == present:
                return True
            time.sleep(1)
        return False

    shutdown()
    check("boot with a display", boot(display=True))
    wait_for("[gui]", 20)
    run("useradd asker"); run("session login asker -n")      # with nobody at the screen no question is asked; root has no desktop
    time.sleep(1)
    text = run("sandboxdemo windows", 30)
    check("a system program gets frameless and chip-less windows, can mark one trusted and it keeps the keyboard",
          "frameless=true nochip=true trusted=true kept=true" in text, text)
    text = run("demo windows", 30)
    check("an app gets none of that, and a new window takes the focus as usual",
          "frameless=false nochip=false trusted=false kept=false" in text, text)
    run("su asker")                                          # a question is put only for the signed-in user's apps
    run("demo ask documents &")
    check("an app with a window raises the prompt app", wait_pid("permd", True, 15), run("cat /proc/procs"))
    run("exit")
    permd = pid_of("permd")
    # The app that asked starts a new prompt app at once, usually in the slot, and so with the PID, of the old
    # one: whether it was ended shows in the serial, not in the PID
    before = serial_of(permd)
    run("su ann")
    text = run(f"kill {permd}")
    run("exit")
    check("an ordinary user cannot end the prompt app", before is not None and serial_of(permd) == before, text)
    text = run(f"kill {permd}")
    end = time.time() + 5
    while serial_of(permd) == before and time.time() < end:
        time.sleep(1)
    check("root can end it", before is not None and serial_of(permd) != before, text + run("cat /proc/tasks"))
    check("the question comes back in a new prompt app", wait_pid("permd", True, 15) and pid_of("permd") is not None, run("cat /proc/procs"))
    run(f"kill {pid_of('demo')}")
    check("the prompt goes away with the app that asked", wait_pid("permd", False, 15), run("cat /proc/procs"))
    text = run("sandbox list")
    check("a question nobody answered stays 'ask'", re.search(r"^demo .*documents=ask", text, re.M) is not None, text)
    text = out.decode(errors="replace")
    check("no crash with a display", "EXCEPTION" not in text and "panic" not in text)

    # ---- executable memory, asked for by two installed packages: one with the jit permission, one without ----
    shutdown()
    senfs_dir = os.path.join(build, "senfs-host")
    made = subprocess.run(["make", "-C", os.path.join(root, "senfs"), "tool", "BUILD=" + senfs_dir],
                          capture_output=True, text=True)
    if made.returncode:
        sys.exit("sandbox: cannot build the senfs tool\n" + (made.stdout + made.stderr)[-2000:])
    sys.path.insert(0, os.path.join(root, "tools"))
    sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'sdk', 'tools'))   # the SDK's tools
    import c3pkg
    senfs = os.path.join(senfs_dir, "senfs")
    disk = os.path.join(build, "disk-jit.img")
    if os.path.exists(disk):
        os.remove(disk)
    subprocess.run([senfs, "mkfs", disk, "--create", "64M"], check=True, stdout=subprocess.DEVNULL)
    program = open(os.path.join(build, "sysimg", "sandboxdemo.elf"), "rb").read()
    seed = c3pkg.load_seed(os.path.join(build, "keys", "pkg-test.key"))     # a third party's key
    # the same program, naming as its dynamic linker a file that "jit-no" writes: its PT_NOTE becomes PT_INTERP
    linker = "/root/.appdata/jit-no/code"
    phoff, phnum = struct.unpack_from("<Q", program, 32)[0], struct.unpack_from("<H", program, 56)[0]
    note = next(at for at in (phoff + 56 * i for i in range(phnum)) if struct.unpack_from("<I", program, at)[0] == 4)
    name = linker.encode() + b"\0"
    header = struct.pack("<IIQQQQQQ", 3, 4, len(program), 0, 0, len(name), len(name), 1)
    interp = program[:note] + header + program[note + 56:] + name
    for app_id, extra, elf in (("jit-yes", {"jit": "app.elf"}, program), ("jit-no", {}, program),
                               ("jit-interp", {}, interp)):
        conf = {"id": app_id, "name": "Test " + app_id, "version": "1.0.0", **extra}
        path = os.path.join(build, app_id + ".c3pkg")
        jit = c3pkg.jit_list(conf, ["app.elf"])             # as "c3pkg.py build" adds it
        with open(path, "wb") as f:
            f.write(c3pkg.pack(conf, [("app.elf", elf)] + ([("app.jit", jit)] if jit else []), seed, pkg_arch))
        subprocess.run([senfs, "put", disk, path, "/data/inbox/%s.c3pkg" % app_id, "--parents"], check=True,
                       stdout=subprocess.DEVNULL)
    check("boot with the packages", boot(), out.decode(errors="replace")[-400:])
    for app_id in ("jit-yes", "jit-no", "jit-interp"):
        expect("install " + app_id, "pkg install /data/inbox/%s.c3pkg" % app_id, 0)

    def jit(app_id, what, path=""):
        rc, text = status("%s jit %s %s" % (app_id, what, path))
        return rc == 0, text

    def allowed(name, app_id, what, path=""):
        ok, text = jit(app_id, what, path)
        check(name, ok and "executable" in text, text)

    def refused(name, app_id, what, path=""):
        ok, text = jit(app_id, what, path)
        check(name, not ok and "refused 13" in text, text)             # EACCES

    # before anybody allowed it, the declaring package of a third party is as the other one
    refused("jit undecided: no writable and executable memory", "jit-yes", "anon-wx")
    expect("allow jit to the package that declares it", "sandbox allow jit-yes jit", 0)
    expect("it cannot be allowed to a package that does not declare it", "sandbox allow jit-no jit", 1)
    allowed("with jit: anonymous writable and executable memory", "jit-yes", "anon-wx")
    allowed("with jit: written memory becomes executable", "jit-yes", "anon-rx")
    refused("without jit: no writable and executable memory", "jit-no", "anon-wx")
    refused("without jit: written memory does not become executable", "jit-no", "anon-rx")
    for app_id in ("jit-yes", "jit-no"):
        refused(app_id + ": a memory file is never executable", app_id, "memfd")
        allowed(app_id + ": its own program file is", app_id, "file", "/data/apps/%s/app.elf" % app_id)
    # a file the app wrote itself is never code, whoever the app runs as: root's files are root's
    for app_id in ("jit-yes", "jit-no"):
        refused(app_id + " as root: a file it wrote is not executable", app_id, "own", "/root/.appdata/%s/code" % app_id)
    # nor is it a dynamic linker: the file is root's, mode 0644, and was written by an app that runs as root
    text = run("ls -l " + linker)
    check("the app left its file, owned by root", "root" in text, text)
    mark = len(out)
    rc, text = status("jit-interp whoami")
    time.sleep(1)
    said = out[mark:].decode(errors="replace")
    check("a file an app wrote is refused as a dynamic linker",
          rc != 0 and "must be installed code" in said, said)
    run("useradd ann")
    run("su ann")
    for app_id in ("jit-yes", "jit-no"):
        refused(app_id + " as a user: a file it wrote is not executable", app_id, "own", "/home/ann/.appdata/%s/code" % app_id)
    run("exit")
    text = out.decode(errors="replace")
    check("no crash in the jit checks", "EXCEPTION" not in text and "panic" not in text)

    # ---- shared libraries: a vendor's library package, an app that depends on it and one that does not ----
    shutdown()
    disk = os.path.join(build, "disk-deps.img")
    if os.path.exists(disk):
        os.remove(disk)
    subprocess.run([senfs, "mkfs", disk, "--create", "64M"], check=True, stdout=subprocess.DEVNULL)
    
    def package(app_id, key, extra, files):
        conf = {"id": app_id, "name": "Test " + app_id, "version": "1.0.0", **extra}
        path = os.path.join(build, app_id + ".c3pkg")
        deps = c3pkg.deps_file(conf)                        # as "c3pkg.py build" adds it
        if deps:
            files = files + [("app.deps", deps)]
        with open(path, "wb") as f:
            f.write(c3pkg.pack(conf, files, c3pkg.load_seed(os.path.join(build, "keys", key)), pkg_arch))
        subprocess.run([senfs, "put", disk, path, "/data/inbox/%s.c3pkg" % app_id, "--parents"], check=True,
                       stdout=subprocess.DEVNULL)

    package("webkit", "pkg-test-vendor.key", {"shared-library": "yes", "abi": "1"},
            [("lib/data.txt", b"of the library\n")])
    package("user-app", "pkg-test.key", {"depends": "webkit:1"}, [("app.elf", program)])
    package("plain-app", "pkg-test.key", {}, [("app.elf", program)])
    check("boot with the packages", boot(), out.decode(errors="replace")[-400:])
    expect("install an app, its library with it", "pkg install /data/inbox/user-app.c3pkg", 0)
    expect("install an app without a library", "pkg install /data/inbox/plain-app.c3pkg", 0)
    shutdown()
    check("boot again", boot(), out.decode(errors="replace")[-400:])
    lib = "/data/apps/webkit/lib/data.txt"
    expect("an app reads the library it depends on", "user-app read " + lib, 0)
    expect("and lists it", "user-app list /data/apps/webkit/lib", 0)
    # reading a library is never a question; what a declaration still gives: tools/helpers-qemu-test.py
    expect("an app that does not depend on it reads it too", "plain-app read " + lib, 0)
    expect("and may map it as code", "plain-app jit file " + lib, 0)
    expect("but cannot write it", "plain-app write " + lib, 1)
    expect("the library cannot be written", "user-app write " + lib, 1)
    expect("nothing can be created in it", "user-app write /data/apps/webkit/lib/new", 1)
    expect("another app's folder stays closed", "user-app read /data/apps/plain-app/app.elf", 1)
    text = run("sandbox list")
    check("the library is no app: not in the app table",
          re.search(r"^webkit ", text, re.M) is None and re.search(r"^user-app ", text, re.M) is not None, text)
    check("and no warning about it at boot", "webkit: no usable manifest" not in out.decode(errors="replace"))
finally:
    if qemu:
        qemu.kill()
print("sandbox: all checks passed" if not failed else f"sandbox: {failed} FAILED (see {log})")
sys.exit(1 if failed else 0)
