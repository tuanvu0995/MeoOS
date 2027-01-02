#!/usr/bin/env python3
"""Prove "kexec" on the emulated PC (docs/kernel/kexec.md).

    SSH_KEY=<private key> tools/kexec-test.py <dir with senos-pc.ext> <second c3os.bin>

Each kexec asks on the screen: the test answers with the emulated USB keyboard, and also checks that Esc, another
key, a key held from before and the serial console do not start anything.

The image is built with KEXEC=1 SSH_KEY=<its public key>; the second kernel is another KEXEC=1 build of it (a
later build time is enough). Sends the second kernel over SSH and starts it, then checks that it runs, that
SSH, the stick and the files still work, that KERNEL.LOG has both kernels, that a wrong SHA-256 and a damaged
file are refused and that the dummy internal disks did not change."""
import hashlib, importlib.util, os, re, shutil, subprocess, sys, threading, time

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("pc", os.path.join(HERE, "pc-boot-test.py"))
sys.argv, args = sys.argv[:2], sys.argv[1:]
pc = importlib.util.module_from_spec(spec)
spec.loader.exec_module(pc)


def scp(local, remote):
    return subprocess.run(["scp", "-O", "-q", "-P", str(pc.SSH_PORT), "-i", pc.SSH_KEY, "-o", "IdentitiesOnly=yes",
                           "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null", "-o", "BatchMode=yes",
                           local, "root@127.0.0.1:" + remote], capture_output=True, text=True, timeout=180)


def key(m, name, down):
    m.qmp("input-send-event", events=[{"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": name}}}])


def answered(m, run, press=None, typed=None, logins=0):
    """Call run() (something that asks for a kexec) and answer the question it brings up."""
    result = []
    m.expect("\0", 1)                                   # take in what the console has so far
    m.pos = len(m.log)
    t = threading.Thread(target=lambda: result.append(run()))
    t.start()
    for _ in range(logins):                             # a tool that uploads first: the question is its last login's
        pc.check(m.expect("logged in from", 180), "the tool logs in")
    time.sleep(6)                                       # the file is read, and the question is armed
    m.screenshot("question")
    if typed:
        m.line(typed)                                   # the serial console's shell, not the question
    if press:
        time.sleep(2)
        key(m, press, True)
        key(m, press, False)
    t.join()
    return result[0]


def main():
    build, second = args
    if not pc.SSH_KEY:
        sys.exit("SSH_KEY must name the private key of the image")
    os.makedirs(pc.OUT, exist_ok=True)
    stick = os.path.join(pc.OUT, "kexec-stick.img")
    pc.build_stick(os.path.join(build, "senos-pc.ext"), stick)
    disks = [os.path.join(pc.OUT, "nvme.img"), os.path.join(pc.OUT, "sata.img")]
    for d in disks:
        with open(d, "wb") as f:
            f.write(os.urandom(32 << 20))
    before = [pc.digest(d) for d in disks]
    with open(second, "rb") as f:
        kernel = f.read()
    good = hashlib.sha256(kernel).hexdigest()

    m = pc.Machine("kexec", stick, disks)
    pc.check(m.login(), "the first kernel boots from the stick")
    time.sleep(10)                                      # the address
    first = pc.ssh("uname -a").stdout.strip()
    pc.check(bool(first), "ssh to the first kernel")
    first_key = pc.host_key()
    pc.check(scp(second, "/root/new.bin").returncode == 0, "the new kernel is copied over SSH")

    r = pc.ssh("kexec /root/new.bin " + "0" * 64)
    pc.check("does not match" in r.stdout, f"a wrong SHA-256 is refused ({r.stdout.strip()[-80:]})")
    damaged = os.path.join(pc.OUT, "damaged.bin")
    with open(damaged, "wb") as f:
        f.write(kernel[:len(kernel) // 2])
    scp(damaged, "/root/bad.bin")
    r = pc.ssh("kexec /root/bad.bin " + hashlib.sha256(kernel[:len(kernel) // 2]).hexdigest())
    pc.check("header does not fit" in r.stdout, f"a cut-off file is refused ({r.stdout.strip()[-80:]})")
    pc.check(pc.ssh("uname -a").stdout.strip() == first, "the running system is untouched after both")

    stuck = os.environ.get("KEXEC_STUCK")               # an image built with KEXEC_TEST_STUCK=1
    ask = lambda: pc.ssh(f"kexec /root/new.bin {good}")
    r = answered(m, ask, press="esc")
    pc.check("cancelled at the keyboard" in r.stdout, f"Esc cancels ({r.stdout.strip()[-80:]})")
    r = answered(m, ask, press="n")
    pc.check("cancelled at the keyboard" in r.stdout, "so does any other key")
    key(m, "y", True)                                   # held since before the question, released after it
    r = answered(m, ask, typed="y")
    key(m, "y", False)
    pc.check("nobody answered" in r.stdout,
             f"a held Y and a y on the serial console do not count; it times out ({r.stdout.strip()[-80:]})")
    # the link drops while the question is up: a Y pressed afterwards answers nothing
    cut = subprocess.Popen(["ssh", "-p", str(pc.SSH_PORT), "-i", pc.SSH_KEY, "-o", "IdentitiesOnly=yes",
                            "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null", "-o", "BatchMode=yes",
                            "root@127.0.0.1", f"kexec /root/new.bin {good}"], stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL)
    time.sleep(8)
    cut.kill()
    cut.wait()
    time.sleep(8)
    key(m, "y", True)
    key(m, "y", False)
    time.sleep(5)
    pc.check(pc.ssh("uname -a").stdout.strip() == first, "a cut connection cancels the question")
    r = answered(m, ask, press="esc")
    pc.check("cancelled at the keyboard" in r.stdout, "and leaves the screen and the keyboard free for the next one")
    pc.check(pc.ssh("uname -a").stdout.strip() == first, "the running system carries on")

    r = answered(m, lambda: pc.ssh(f"echo kept-over-kexec > /root/kx.txt; kexec /root/new.bin {good}"), press="y")
    pc.check("confirmed, starting it" in r.stdout, f"kexec accepts the file ({(r.stdout + r.stderr).strip()[-80:]})")
    if stuck:
        pc.check(m.expect("a device did not stop", 60), "a device that does not stop is noticed")
        pc.check(m.login() and "a new kernel starts" not in m.log.decode("latin1"),
                 "and the machine restarts through the firmware instead")
        m.close()
        pc.check([pc.digest(d) for d in disks] == before, "internal: the dummy disks are byte-identical")
        print(f"\n{len(pc.failures)} failure(s); files in {pc.OUT}")
        return 1 if pc.failures else 0
    pc.check(m.expect("a new kernel starts", 60), "the old kernel hands over")
    pc.check(m.login(), "the new kernel reaches a shell")
    pc.cores_online(m.log.decode("latin1").split("a new kernel starts")[-1], "the new kernel")
    want = min(int(os.environ.get("QEMU_SMP", "4")), 32)
    time.sleep(10)
    info, times = pc.ssh("cat /proc/cpuinfo").stdout, pc.ssh("cat /proc/cpus").stdout
    pc.check(info.count("processor\t:") == want and info.rstrip().split("\n")[-1].startswith(("cpu MHz", "platform")),
             f"/proc/cpuinfo lists all {want} cores completely ({info.count('processor')})")
    lines = times.strip().split("\n")
    pc.check(len(lines) == want + 1 and all(len(line.split()) == 3 for line in lines[1:]),
             f"/proc/cpus lists all {want} cores completely ({len(lines) - 1})")
    time.sleep(10)
    now = pc.ssh("uname -a").stdout.strip()
    pc.check(bool(now) and now != first, f"ssh to the new kernel, another build ({now[-40:]})")
    pc.check(pc.host_key() == first_key, "the same SSH host key")
    pc.check("kept-over-kexec" in pc.ssh("cat /root/kx.txt").stdout, "a file written before is there")

    # once more, from the new kernel, through the tool that sends only approved kernels
    approved = os.path.join(pc.OUT, "approved.txt")
    env = dict(os.environ, MEOOS_SSH_OPTIONS="-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o BatchMode=yes")
    send = [sys.executable, os.path.join(HERE, "kexec-send.py"), "--approved", approved, "--key", pc.SSH_KEY,
            "--port", str(pc.SSH_PORT), "127.0.0.1", second]
    open(approved, "w").write("# nothing yet\n")
    r = subprocess.run(send, env=env, capture_output=True, text=True, timeout=180)
    pc.check(r.returncode != 0 and "not an approved kernel" in r.stderr, "the send tool refuses a kernel not on the list")
    open(approved, "w").write(f"{good} test 2000-01-01\n")
    r = answered(m, lambda: subprocess.run(send, env=env, capture_output=True, text=True, timeout=180), press="y", logins=2)
    pc.check(pc.ssh("ls /root/kexec.bin").returncode != 0, "the upload is not left on the disk")
    pc.check(r.returncode == 0, f"the send tool sends an approved one ({(r.stdout + r.stderr).strip()[-80:]})")
    pc.check(m.expect("a new kernel starts", 60) and m.login(), "a second kexec in a row")
    time.sleep(3)
    m.close()
    log = m.log.decode("latin1")
    pc.cores_online(log.split("a new kernel starts")[-1], "the kernel of the second kexec")
    pc.check("DID NOT STOP" not in log and "EXCEPTION" not in log, "every device stopped, no fault")
    pc.check(log.count("00:03.0 stopped") >= 2 and log.count("00:02.0 stopped") >= 2,
             "both the USB controller and the network card were stopped each time")
    text = pc.log_file(stick)
    kernels = len(re.findall(r"(?:MeoOS|c3os) \S+ on amd64", text))  # the first may be another version, or from before the new name
    pc.check(kernels >= 3 and "a new kernel starts" in text, f"KERNEL.LOG holds all three kernels ({kernels})")
    pc.check([pc.digest(d) for d in disks] == before, "internal: the dummy NVMe and SATA disks are byte-identical")
    print(f"\n{len(pc.failures)} failure(s); files in {pc.OUT}")
    return 1 if pc.failures else 0


if __name__ == "__main__":
    sys.exit(main())
