#!/usr/bin/env python3
"""The developer mark in QEMU (docs/security/developer-mark.md): who gets it, who is refused it, what it may start.

usage: [ARCH=amd64] tools/devmark-test.py [build directory]    (default: build-arm64, or build-amd64)

Builds a TESTS=1 image in <build directory>-tests, or uses the one C3_TEST_IMAGE names. The sessions are made by
the test command "proctest devsh", which stands in for a terminal or SSH session of another user; "proctest
devswitch" sets the sandbox's switch without its question for consent. A log is left only if a check fails."""
import os
import subprocess
import sys
import tempfile

root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(root, "tests"))
from qemu_console import Console

amd64 = os.environ.get("ARCH") == "amd64"
build = os.environ.get("C3_TEST_IMAGE")
if not build:
    build = os.path.join(root, (sys.argv[1] if len(sys.argv) > 1 else "build-amd64" if amd64 else "build-arm64").rstrip("/") + "-tests")
    made = subprocess.run(["nice", "make", "-C", root, "-j4", "BUILD=" + build, "TESTS=1"]
                          + (["SOC=qemu-pc"] if amd64 else []), capture_output=True, text=True)
    if made.returncode:
        sys.exit("devmark-test: the build failed:\n" + (made.stdout + made.stderr)[-3000:])

tmp = tempfile.mkdtemp()
log = os.path.join(tmp, "console.log")
console = Console(os.path.join(build, "c3os.bin" if amd64 else "c3os.elf"), os.path.join(tmp, "disk.img"),
                  mem="2G" if amd64 else "256M", log=log, amd64=amd64)
failed = 0


def run(cmd):
    return console.run(cmd, timeout=90)[0]


def check(name, cmd, want, unwanted=None):
    global failed
    out = run(cmd)
    ok = want in out and (unwanted is None or unwanted not in out)
    print(("ok   " if ok else "FAIL ") + name + ("" if ok else "\n     " + out.strip().replace("\n", "\n     ")))
    failed += not ok


def dev(line, uid=1000):
    return "proctest devsh %d '%s'" % (uid, line)


try:
    console.login(timeout=120)
    run("useradd ann")
    run("useradd bob")
    for folder in ("/usr", "/usr/bin", "/home/ann/Developer", "/data", "/data/apps", "/data/apps/probe"):
        run("mkdir " + folder)
    for path in ("/usr/bin/devprobe", "/usr/bin/open", "/home/ann/Developer/devprobe", "/tmp/devprobe",
                 "/data/apps/probe/app.elf"):
        run("proctest devput " + path)
    run("chmod 777 /usr/bin/open")
    run("echo '#!/usr/bin/devprobe' > /usr/bin/script")
    run("echo '#!/system/apps/chello' > /usr/bin/sysscript")
    run("proctest devput /usr/bin/sh")
    run("echo '#!/bin/sh' > /usr/bin/shscript")
    run("chmod 755 /usr/bin/shscript")
    run("echo '#!/bin/devprobe' > /usr/bin/binscript")
    run("chmod 755 /usr/bin/binscript")
    run("echo /usr/bin/devprobe > /tmp/run.sh")
    run("chmod 755 /usr/bin/script /usr/bin/sysscript")
    for name, owner in (("owned", "ann"), ("foreign", "bob")):
        run("proctest devput /home/ann/Developer/" + name)
        run("chown %s /home/ann/Developer/%s" % (owner, name))
    check("the new user is 1000", "cat /etc/passwd", "ann:x:1000:")

    on, off = "devprobe: mark 1", "devprobe: mark 0"
    check("switch off: no mark", dev("/usr/bin/devprobe"), off)
    run("proctest devswitch 1000 on")
    check("a root tool under /usr", dev("/usr/bin/devprobe"), on)
    check("a build output under ~/Developer", dev("/home/ann/Developer/devprobe"), on)
    check("the user's own file there", dev("/home/ann/Developer/owned"), on)
    check("another user's file there", dev("/home/ann/Developer/foreign"), off)
    check("a file elsewhere", dev("/tmp/devprobe"), off)
    check("an installed app", dev("/data/apps/probe/app.elf"), off)
    check("a file under /usr that others may write", dev("/usr/bin/open"), off)
    check("uid 0", dev("/usr/bin/devprobe", 0), off)
    check("not a developer session: the console", "/usr/bin/devprobe", off)
    check("sh -c", dev('sh -c /usr/bin/devprobe'), off)
    check("a script of the shell", dev("sh /tmp/run.sh"), off)
    check("a service or cron line of a marked task", "proctest devjob 1000 /usr/bin/devprobe", off)

    check("a pipeline", dev("/usr/bin/devprobe | cat"), on)
    check("a background job", dev("/usr/bin/devprobe & sleep 3"), on)
    check("spawn inherits", dev("/usr/bin/devprobe spawn /usr/bin/devprobe"), on)
    check("spawn of a build output", dev("/usr/bin/devprobe spawn /home/ann/Developer/devprobe"), on)
    check("execve keeps it", dev("/usr/bin/devprobe exec /usr/bin/devprobe"), on)
    check("no system program by spawn", dev("/usr/bin/devprobe spawn /system/apps/chello"), "devprobe: spawn -13", "Hello")
    check("no system program by name", dev("/usr/bin/devprobe spawn chello"), "devprobe: spawn -13", "Hello")
    check("no system program by execve", dev("/usr/bin/devprobe exec /system/apps/chello"), "devprobe: exec -13", "Hello")
    check("nothing from elsewhere", dev("/usr/bin/devprobe spawn /tmp/devprobe"), "devprobe: spawn -13")
    check("nor another user's file", dev("/usr/bin/devprobe spawn /home/ann/Developer/foreign"), "devprobe: spawn -13")
    check("a script, from the shell", dev("/usr/bin/script"), on)
    check("a script naming /bin/sh gets /usr/bin/sh", dev("/usr/bin/shscript"), on)
    check("a script, spawned", dev("/usr/bin/devprobe spawn /usr/bin/script"), on)
    check("spawned, one naming /bin/<name>", dev("/usr/bin/devprobe spawn /usr/bin/binscript"), on)
    check("and by execve", dev("/usr/bin/devprobe exec /usr/bin/binscript"), on)
    check("a script naming a system program", dev("/usr/bin/devprobe spawn /usr/bin/sysscript"), "devprobe: spawn -13", "Hello")
    run("echo '#!/usr/bin/devprobe read' > /home/ann/Developer/script.sh")
    run("chown ann /home/ann/Developer/script.sh")
    run("chmod 755 /home/ann/Developer/script.sh")
    check("a script in ~/Developer is read by its interpreter", dev("/home/ann/Developer/script.sh"), "devprobe: read 25")
    check("also when a marked program starts it", dev("/usr/bin/devprobe spawn /home/ann/Developer/script.sh"),
          "devprobe: read 25")
    check("also by execve", dev("/usr/bin/devprobe exec /home/ann/Developer/script.sh"), "devprobe: read 25")
    check("a marked program reads it", dev("/usr/bin/devprobe read /home/ann/Developer/script.sh"), "devprobe: read 25")
    check("and by a path from its own folder",
          dev("cd /home/ann/Developer; /usr/bin/devprobe read script.sh"), "devprobe: read 25")
    for folder in ("/", "/home", "/home/ann", "/usr", "/home/ann/Developer"):
        check("mkdir of %s says it is there" % folder, dev("/usr/bin/devprobe mkdir " + folder), "devprobe: mkdir -17")
    for folder in ("/", "/home", "/home/ann", "/home/ann/", ".."):
        line = "cd /home/ann/Developer; /usr/bin/devprobe pass " + folder
        check("%s is passed through" % folder, dev(line), "devprobe: pass stat 0 chdir 0 open 0 readlink -22")
        check("%s is not listed, and its descriptor does no more" % folder, dev(line),
              "devprobe: fd list -13 fchdir 0 size 0 chmod -22 below -20")
    run("mkdir /home/bob/secret")
    for folder in ("/home/bob", "/home/bob/secret", "/home/bob/nothing", "/home/ann/Documents", "/tmp", "/data"):
        check("%s stays closed" % folder, dev("/usr/bin/devprobe pass " + folder),
              "devprobe: pass stat -13 chdir -13 open -13 readlink -13")
    check("another user's home is not listed", dev("/usr/bin/devprobe read /home/bob/secret"), "devprobe: read -13")
    run("chown ann /home/ann/Developer")
    check("mkdir -p below ~/Developer", dev("/usr/bin/devprobe mkdirp /home/ann/Developer/f/g"), "devprobe: mkdirp 0")
    check("the folders are there", "ls /home/ann/Developer/f", "g")
    check("mkdir -p into another home", dev("/usr/bin/devprobe mkdirp /home/bob/f"), "devprobe: mkdirp -13")
    check("close_range closes, marks, and refuses a wrong range", dev("/usr/bin/devprobe closerange"),
          "devprobe: closerange 0 0 -22 left 0 -9 -9 flag 1")
    check("git settings that are not there: no such file", dev("/usr/bin/devprobe stat /home/ann/.gitconfig"), "devprobe: stat -2")
    check("the same for the system's", dev("/usr/bin/devprobe stat /etc/gitconfig"), "devprobe: stat -2")
    run("echo name > /home/ann/.gitconfig")
    run("chown ann /home/ann/.gitconfig")
    check("git settings are read", dev("/usr/bin/devprobe read /home/ann/.gitconfig"), "devprobe: read 5")
    run("echo secret > /home/ann/.git-credentials")
    check("git's passwords stay closed", dev("/usr/bin/devprobe read /home/ann/.git-credentials"), "devprobe: read -13")
    check("the certificates are read", dev("/usr/bin/devprobe read /etc/ssl/certs/ca-certificates.crt"), "devprobe: read 512")
    check("no signal outside its descendants", dev("/usr/bin/devprobe kill 1"), "devprobe: kill -3")
    check("it is told of itself alone", dev("/usr/bin/devprobe tasks"), "devprobe: sees 1 tasks")
    run("proctest devswitch 1000 off")
    check("switched off again", dev("/usr/bin/devprobe"), off)
finally:
    console.p.kill()
    console.p.wait()

if failed:
    sys.exit("devmark-test: %d FAILED, console log: %s" % (failed, log))
for f in os.listdir(tmp):
    os.unlink(os.path.join(tmp, f))
os.rmdir(tmp)
print("devmark-test: all passed")
