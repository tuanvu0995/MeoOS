#!/usr/bin/env python3
"""The owner's installation from end to end, in QEMU (docs/system/installer-design.md, "Keeping the files").

    SSH_KEY=<private key> tools/installed-ssh-test.py <dir>

<dir> holds what the builds below make (all with KEXEC=1; A, B: two throwaway update keys, S: a spare of A):
    stick-a.img   install stick (pc-image, SSH_KEY) that installs 0.1.0; keys A and S
    stick-b.img   the same with the keys B: a reinstallation that changes keys
    main.upd      0.1.1 signed with A        spare.upd   0.1.2 signed with S
    bad.upd       0.1.3 signed with A, UPDATE_DEFS=-DUPDATE_TEST_BOOTFAIL
    new.upd       0.1.4 signed with B
    kexec.bin     a kernel with DISK_INTERNAL_ROOT=1
    grant.bin     the kernel of an install stick

The installer of the real stick image installs onto a virtual NVMe disk. The installed system is then used over
SSH alone: updates into the other slot with a file of the owner's kept, the fallback from a slot that does not
start, kexec twice in a row and its refusals, and a reinstallation with the files kept, which must leave the data
partition byte-identical and be offered for no other data partition. OVMF_CODE and OVMF_VARS name the firmware.
Virtual disks only. Exit status 1 if a check fails."""
import hashlib, importlib.util, os, shutil, struct, subprocess, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
D = os.path.abspath(sys.argv[1])
KEY = os.environ["SSH_KEY"]
sys.argv = ["installed-ssh-test", D, D + "/main.upd"]
spec = importlib.util.spec_from_file_location("it", os.path.join(HERE, "install-test.py"))
it = importlib.util.module_from_spec(spec)
spec.loader.exec_module(it)
it.OUT = os.path.join(D, "ssh-test")
check = it.check
PORT = 2299
NIC = ["-netdev", f"user,id=n,hostfwd=tcp:127.0.0.1:{PORT}-:22", "-device", "virtio-net-pci,netdev=n"]
DISK = os.path.join(it.OUT, "nvme.img")
OPTIONS = ["-i", KEY, "-o", "IdentitiesOnly=yes", "-o", "StrictHostKeyChecking=no", "-o",
           "UserKnownHostsFile=/dev/null", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10", "-o", "LogLevel=ERROR"]


def drain(m, seconds):
    """Take in the console, so that QEMU never waits for it."""
    m.expect("\0\0never", seconds)


def run(m, args, timeout=300, meanwhile=None):
    p = subprocess.Popen(args, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    end = time.time() + timeout
    while p.poll() is None and time.time() < end:
        drain(m, 1)
        if meanwhile:
            meanwhile()
    if p.poll() is None:
        p.kill()
    return p.returncode, p.communicate()[0].decode("latin1")


def ssh(m, command, **more):
    return run(m, ["ssh", "-p", str(PORT), *OPTIONS, "root@127.0.0.1", command], **more)


def put(m, local, remote):
    return run(m, ["scp", "-O", "-q", "-P", str(PORT), *OPTIONS, local, "root@127.0.0.1:" + remote])[0] == 0


def up(m, timeout=400):
    end = time.time() + timeout
    while time.time() < end:
        if ssh(m, "true", timeout=30)[0] == 0:
            return True
        drain(m, 3)
    return False


def status(m):
    return ssh(m, "update status")[1]


def settled(m, version, timeout=400):
    """Waits until the system named by 'update status' is version and no trial or restart is open."""
    end, text = time.time() + timeout, ""
    while time.time() < end:
        text = status(m)
        line = next((l for l in text.splitlines() if l.startswith("system:")), "")
        if f"version {version} (" in line and "on trial" not in line and "restart to use" not in line:
            return True
        drain(m, 5)
    print(text)
    return False


def apply(m, name):
    check(put(m, os.path.join(D, name), "/var/upd/system.upd"), f"{name} is copied to /var/upd")
    at = len(m.log)
    code, text = ssh(m, "update apply /var/upd/system.upd -r")
    print(text.strip()[-600:])
    m.pos = at
    return text


def kept(m, what):
    code, text = ssh(m, "cat /root/keep; sha256sum /root/big")
    check("owner-file" in text and BIG[0] in text, f"the owner's files are there {what}")


def kexec(m, path, digest):
    """The command with Y pressed on the emulated keyboard while it waits."""
    last = [time.time()]

    def press():
        if time.time() - last[0] > 4:
            m.key("y")
            last[0] = time.time()

    return ssh(m, f"kexec {path} {digest}", timeout=200, meanwhile=press)[1]


def data_partition():
    """(first byte, bytes) of the data partition of the installed disk, from its table."""
    with open(DISK, "rb") as f:
        f.seek(1024)
        entries = f.read(128 * 128)
    for i in range(128):
        e = entries[128 * i:128 * i + 128]
        if e[56:].decode("utf-16le").rstrip("\0") == "MeoOS data":
            first, last = struct.unpack("<QQ", e[32:48])
            return first * 512, (last - first + 1) * 512
    return None


def data_digest():
    first, size = data_partition()
    h = hashlib.sha256()
    with open(DISK, "rb") as f:
        f.seek(first)
        while size:
            block = f.read(min(size, 1 << 22))
            h.update(block)
            size -= len(block)
    return h.hexdigest()


def stick(name):
    return ["-drive", f"if=none,id=stick,format=raw,file={os.path.join(D, name)},snapshot=on",
            "-device", "usb-storage,bus=xhci.0,drive=stick,bootindex=0"]


def install(name, keep):
    """From the stick's first start to the end of the installer; keep: the third button."""
    m = it.Machine("keep" if keep else "install", stick(name) + it.nvme(0, DISK, "DATADISK0001"))
    try:
        it.session(m)
        if not keep:
            it.ask_to_install(m)
        else:
            m.line("installer &")
            time.sleep(15)
            it.keys(m, "tab", "tab", "ret")
            time.sleep(8)
            it.keys(m, "down", "ret")
            check(m.expect("can be reinstalled with its files kept", 60), "keeping the files is offered for this disk")
            time.sleep(5)
            m.screenshot("confirm")
            it.keys(m, "tab", "tab", "tab", "spc")
            time.sleep(8)
            m.screenshot("password")
            m.type("password1\t0001\n")
            check(it.question_shown(m), "the question is asked at the machine")
            m.screenshot("question-keep")
        check(it.press_y(m, "[disks] MeoOS is installed") or m.expect("[disks] MeoOS is installed", 900),
              f"{'the reinstallation' if keep else 'the installation'} ends well")
        time.sleep(3)
    finally:
        m.stop()


def not_offered(name, what):
    """The confirmation of a disk whose data partition is not as it was: no line that keeping is offered."""
    m = it.Machine("refused", stick(name) + it.nvme(0, DISK, "DATADISK0001"))
    try:
        it.session(m)
        m.line("installer &")
        time.sleep(15)
        it.keys(m, "tab", "tab", "ret")
        time.sleep(8)
        it.keys(m, "down", "ret")
        said = m.expect("can be reinstalled with its files kept", 45)
        m.screenshot("confirm-" + what.split()[0])
        check(not said, f"keeping the files is not offered for {what}")
    finally:
        m.stop()


def changed_bytes(at, new):
    with open(DISK, "r+b") as f:
        f.seek(at)
        old = f.read(len(new))
        f.seek(at)
        f.write(new)
    return old


def main():
    global BIG
    shutil.rmtree(it.OUT, ignore_errors=True)
    os.makedirs(it.OUT)
    with open(DISK, "wb") as f:
        f.truncate(8 << 30)
    big = os.path.join(it.OUT, "big")
    with open(big, "wb") as f:
        f.write(os.urandom(20 << 20))
    BIG = [it.digest(big)]

    install("stick-a.img", False)

    m = it.Machine("installed", NIC + it.nvme(0, DISK, "DATADISK0001"))
    try:
        check(up(m), "the installed disk starts alone and takes the owner's key over SSH")
        code, text = ssh(m, "ls -l /root/.ssh /var/upd; cat /etc/ssh/sshd_config /etc/services.off")
        print(text)
        check("PasswordAuthentication no" in text and "+sshd" in text, "SSH takes keys only")
        check(put(m, big, "/root/big") and ssh(m, "echo owner-file > /root/keep; sync")[0] == 0, "files are written")
        check(settled(m, "0.1.0"), "0.1.0 runs")
        print(status(m))

        apply(m, "main.upd")
        check(m.expect("login: ", 400) and up(m) and settled(m, "0.1.1"), "0.1.1 is applied over SSH and confirmed")
        print(status(m))
        kept(m, "after the update")

        apply(m, "spare.upd")
        check(m.expect("login: ", 400) and up(m) and settled(m, "0.1.2"), "an update signed with the spare key runs")
        print(status(m))
        kept(m, "after the second update")

        text = apply(m, "new.upd")
        check("signature" in text.lower(), "an update signed with another key is refused")

        check("EXCEPTION" not in m.log.decode("latin1"), "no fault up to here")
        apply(m, "bad.upd")               # its kernel faults on purpose, three times
        m.expect("login: ", 900)            # its three tries end before a login, then the fallback comes up
        check(up(m) and settled(m, "0.1.2", 900), "a slot that does not start is given up: 0.1.2 runs again")
        text = status(m)
        print(text)
        check("rolled back" in text, "update status says it was rolled back")
        faulted = len(m.log)
        kept(m, "after the fallback")

        with open(os.path.join(D, "kexec.bin"), "rb") as f:
            digest = hashlib.sha256(f.read()).hexdigest()
        with open(os.path.join(D, "grant.bin"), "rb") as f:
            grant = hashlib.sha256(f.read()).hexdigest()
        check(put(m, os.path.join(D, "grant.bin"), "/root/grant.bin"), "the install stick's kernel is copied")
        text = kexec(m, "/root/grant.bin", grant)
        print(text.strip())
        check("write other disks" in text, "a kernel that writes other disks is not started")
        check(put(m, os.path.join(D, "kexec.bin"), "/root/kexec.bin"), "a kernel is copied")
        for n in (1, 2):
            at = len(m.log)
            text = kexec(m, "/root/kexec.bin", digest)
            print(text.strip())
            m.pos = at
            check("confirmed, starting it" in text and m.expect("a new kernel starts", 120), f"kexec {n}")
            check(m.expect("login: ", 400) and up(m), f"the system is up after kexec {n}")
            kept(m, f"after kexec {n}")
        ssh(m, "sync")
        check(b"EXCEPTION" not in m.log[faulted:], "no fault after the fallback, kexec included")
    finally:
        m.stop()

    m = it.Machine("pending", NIC + it.nvme(0, DISK, "DATADISK0001"))
    try:
        check(up(m), "the firmware starts it again after kexec")
        check(put(m, os.path.join(D, "spare.upd"), "/var/upd/system.upd"), "an image is copied")
        print(ssh(m, "update apply /var/upd/system.upd")[1].strip()[-400:])
        with open(os.path.join(D, "kexec.bin"), "rb") as f:
            digest = hashlib.sha256(f.read()).hexdigest()
        put(m, os.path.join(D, "kexec.bin"), "/root/kexec.bin")
        text = ssh(m, f"kexec /root/kexec.bin {digest}", timeout=120)[1]
        print(text.strip())
        check("on trial or waits" in text, "no kexec while an update waits for its trial")
        ssh(m, "reboot")
        m.expect("login: ", 400)
        check(up(m) and settled(m, "0.1.2"), "and it runs after the restart")
        kept(m, "after all that")
        ssh(m, "sync")
        time.sleep(3)
    finally:
        m.stop()

    # a data partition that is not the installer's: its type, then its volume
    first, size = data_partition()
    subprocess.run([sys.executable, "-c", RETYPE, DISK], check=True)
    not_offered("stick-b.img", "another type of data partition")
    subprocess.run([sys.executable, "-c", RETYPE, DISK], check=True)    # and back
    middle = first + size // 4096 // 2 * 4096
    a, b = changed_bytes(first, bytes(1 << 20)), changed_bytes(middle, bytes(1 << 20))
    not_offered("stick-b.img", "a data partition without its volume")
    changed_bytes(first, a)
    changed_bytes(middle, b)

    before = data_digest()
    install("stick-b.img", True)
    check(data_digest() == before, "the data partition is byte-identical after the reinstallation")

    m = it.Machine("after-keep", NIC + it.nvme(0, DISK, "DATADISK0001"))
    try:
        check(up(m), "the reinstalled disk starts and takes the same SSH key")
        check(settled(m, "0.1.0"), "it runs the stick's system from slot A")
        print(status(m))
        kept(m, "after the reinstallation")
        text = apply(m, "main.upd")
        check("signature" in text.lower(), "the old update key is no longer taken")
        apply(m, "new.upd")
        check(m.expect("login: ", 400) and up(m) and settled(m, "0.1.4"), "an update signed with the new key runs")
        kept(m, "after that update")
    finally:
        m.stop()

    for f in (DISK, big):
        os.remove(f)
    print(f"{len(failures())} failed")
    sys.exit(1 if failures() else 0)


def failures():
    return it.failures


# Changes the type of the partition named "MeoOS data" in both copies of a GPT, check sums included
RETYPE = r'''
import struct, sys, zlib
with open(sys.argv[1], "r+b") as f:
    f.seek(0, 2)
    for head in (512, f.tell() - 512):
        f.seek(head)
        h = bytearray(f.read(92))
        lba, count, size = struct.unpack("<Q", h[72:80])[0], *struct.unpack("<II", h[80:88])
        f.seek(lba * 512)
        t = bytearray(f.read(count * size))
        for i in range(count):
            if t[i * size + 56:i * size + 128].decode("utf-16le").rstrip("\0") == "MeoOS data":
                t[i * size] ^= 1
        f.seek(lba * 512)
        f.write(t)
        h[88:92] = struct.pack("<I", zlib.crc32(t))
        h[16:20] = bytes(4)
        h[16:20] = struct.pack("<I", zlib.crc32(h))
        f.seek(head)
        f.write(h)
'''

if __name__ == "__main__":
    main()
