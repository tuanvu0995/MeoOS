#!/usr/bin/env python3
"""An interactive ssh session started from the Terminal app, in QEMU (docs/network/ssh.md).

usage: tools/ssh-term-test.py <build directory>          (needs `make BUILD=<dir>` first, and OpenSSH here)

Boots the system with its desktop (no window on this computer), opens the Terminal app, and types into it
through QEMU's keyboard and mouse: `ssh` to an OpenSSH server that this script starts on 127.0.0.1:52231
(the guest reaches it as 10.0.2.2) with a host key and an authorized_keys file of its own. In the session
it runs `stty size`, `top`, maximizes the Terminal window, runs `stty size` again, edits a file with `vi`,
and leaves with `exit`. What is checked is what arrived on this computer (the terminal sizes before and after
the resize, TERM, the file vi wrote) and that the keys go to the local shell again afterwards. Screenshots
of every stage and the serial log are written to <build directory>/term-test/ for a person to look at:
a picture cannot be checked by this script. It writes four small files to /tmp here and removes them."""
import os, re, shutil, socket, subprocess, sys, tempfile, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import guiperf

build, port = sys.argv[1], 52231
out = os.path.join(build, "term-test"); os.makedirs(out, exist_ok=True)
work = tempfile.mkdtemp(prefix="c3os-term-")
disk = os.path.join(work, "disk.img"); open(disk, "wb").truncate(64 << 20)
me = os.environ["USER"]
real_popen = subprocess.Popen
def popen(args, **kw):          # the driver's QEMU has no network: add one that reaches this computer as 10.0.2.2
    if args[0].startswith("qemu-system"):
        args = args + ["-netdev", "user,id=n0", "-device", "virtio-net-device,netdev=n0", "-device", "virtio-rng-device"]
    return real_popen(args, **kw)
guiperf.subprocess.Popen = popen
vm = guiperf.VM(os.path.join(build, "c3os.elf"), disk, out, tag="term")
guiperf.subprocess.Popen = real_popen
sshd = None
KEYS = {" ": ("spc", 0), "\n": ("ret", 0), ".": ("dot", 0), ",": ("comma", 0), "-": ("minus", 0), "/": ("slash", 0), ";": ("semicolon", 0),
        ">": ("dot", 1), "@": ("2", 1), "$": ("4", 1), ":": ("semicolon", 1), "!": ("1", 1), "~": ("grave_accent", 1), "_": ("minus", 1), "'": ("apostrophe", 0)}
def typ(text, dt=0.06):
    for c in text:
        q, sh = KEYS.get(c, (c.lower(), c.isupper()))
        vm.key(q, shift=bool(sh)); time.sleep(dt)
results = []
def check(name, ok, detail=""):
    results.append(ok); print(("ok   " if ok else "FAIL ") + name + ("" if ok else "   " + str(detail)[-300:])); sys.stdout.flush()
try:
    vm.login()
    for _ in range(30):
        if "10.0.2.15" in vm.sh("ifconfig"): break
        time.sleep(1)
    t = vm.sh("ssh-keygen")
    pub = [l for l in t.splitlines() if l.startswith("ssh-ed25519 ")]
    check("ssh-keygen on the guest", len(pub) == 1, t)
    T = lambda n: os.path.join(work, n)
    subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", T("hostkey")], check=True)
    open(T("authorized_keys"), "w").write(pub[0] + "\n")
    open(T("sshd.conf"), "w").write("\n".join(["ListenAddress 127.0.0.1", f"Port {port}", "HostKey " + T("hostkey"), "PidFile " + T("pid"),
        "AuthorizedKeysFile " + T("authorized_keys"), "StrictModes no", "UsePAM no", "PasswordAuthentication no", "KbdInteractiveAuthentication no"]) + "\n")
    sshd = subprocess.Popen(["/usr/sbin/sshd", "-D", "-e", "-f", T("sshd.conf")], stdout=subprocess.DEVNULL, stderr=open(os.path.join(out, "sshd.log"), "w"))
    time.sleep(1.5)
    for f in ("/tmp/c3os-ts1", "/tmp/c3os-ts2", "/tmp/c3os-vi-test", "/tmp/c3os-term"):
        if os.path.exists(f): os.unlink(f)
    # first contact from the serial console, to store the host key (the question itself is covered by ssh-test.py)
    vm.send(f"ssh -p {port} {me}@10.0.2.2 true\r"); vm.wait_for("yes or no: ", 30); vm.send("yes\r"); vm.wait_for(guiperf.PROMPT, 30)
    vm.sh("terminal &"); time.sleep(4)
    wins = vm.windows()
    w = next((v for k, v in wins.items() if "erminal" in k), None)
    check("the Terminal app has a window", w is not None, wins)
    vm.click(w.x + w.w // 2, w.y + 60 + w.h // 2); time.sleep(0.5)
    typ(f"ssh -p {port} {me}@10.0.2.2\n"); time.sleep(6)
    vm.shot("1-logged-in.png")
    typ("stty size > /tmp/c3os-ts1; echo $TERM > /tmp/c3os-term\n"); time.sleep(2)
    typ("top\n"); time.sleep(5); vm.shot("2-top.png"); typ("q"); time.sleep(1.5)
    wins = vm.windows(); w = next(v for k, v in wins.items() if "erminal" in k)
    vm.click(*w.button(2)); time.sleep(3)                   # maximize: the session must be told the new size
    typ("stty size > /tmp/c3os-ts2\n"); time.sleep(2)
    vm.shot("3-maximized.png")
    typ("vi /tmp/c3os-vi-test\n"); time.sleep(3); typ("ihello from the MeoOS terminal"); time.sleep(0.5); vm.shot("4-vi.png")
    vm.key("esc"); time.sleep(0.3); typ(":wq\n"); time.sleep(2)
    typ("exit\n"); time.sleep(4); vm.shot("5-after-exit.png")
    typ("echo back-on-c3os > /tmp/local-marker\n"); time.sleep(2); vm.shot("6-local-prompt.png")
    rd = lambda f: open(f).read().strip() if os.path.exists(f) else None
    s1, s2 = rd("/tmp/c3os-ts1"), rd("/tmp/c3os-ts2")
    check("the remote terminal has the size of the Terminal window", bool(s1) and re.fullmatch(r"\d+ \d+", s1) is not None and s1 != "0 0", s1)
    check("TERM is xterm-256color on the other side", rd("/tmp/c3os-term") == "xterm-256color", rd("/tmp/c3os-term"))
    check("after maximizing the remote terminal is larger (window-change arrived)", bool(s1 and s2) and int(s2.split()[0]) > int(s1.split()[0]) and int(s2.split()[1]) > int(s1.split()[1]), f"{s1} -> {s2}")
    check("vi over the session wrote what was typed", rd("/tmp/c3os-vi-test") == "hello from the MeoOS terminal", rd("/tmp/c3os-vi-test"))
    t = vm.sh("cat /tmp/local-marker; ps")
    check("after exit the keys go to the local shell again", "back-on-c3os" in t, t)
    check("no ssh process is left, nothing crashed", not any(l.rstrip().endswith(" ssh") for l in t.splitlines()) and "EXCEPTION" not in vm.all, t)
    print("sizes:", s1, "->", s2)
finally:
    if sshd: sshd.terminate()
    vm.p.kill()
    for f in ("/tmp/c3os-ts1", "/tmp/c3os-ts2", "/tmp/c3os-vi-test", "/tmp/c3os-term"):
        if os.path.exists(f): os.unlink(f)
    shutil.rmtree(work, ignore_errors=True)
print("FAILED" if not all(results) else "passed")
