#!/usr/bin/env python3
"""System updates of an installed disk, from the firmware up (docs/system/updates.md, "An installed PC disk").

    tools/installed-update-test.py [build dir]
        (default: build-amd64; needs `make SOC=qemu-pc BUILD=<dir> DISK_INTERNAL_ROOT=1 <dir>/c3os.bin
        <dir>/system.upd` first, and a built senfs tool)

tests/host/installwrite_test writes the disk into a sparse file; this puts a data volume with two newer images on
it and starts it with OVMF in QEMU q35 as the only NVMe disk. Checked: an update goes to the other slot, is tried
and confirmed; a system that is never confirmed is given up after three starts; a slot that does not verify is
left at once. OVMF_CODE and OVMF_VARS name the firmware files, UPDATE_SIGN_KEY the key of the build (default:
.test-keys/update-test-key). Virtual disks only. Exit status 1 if a check fails.

INSTALLED_DISK=<file> runs the same cycle on a disk that the installer app made (tools/install-test.py with
KEEP_INSTALLED) in place of one written by the host test; the file is changed."""
import os, select, shutil, struct, subprocess, sys, tempfile, time, uuid
import hostsdk  # noqa: F401  (SDKROOT on macOS)

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
BUILD = sys.argv[1] if len(sys.argv) > 1 else "build-amd64"
KEY = os.environ.get("UPDATE_SIGN_KEY", os.path.join(ROOT, ".test-keys/update-test-key"))
OUT = os.path.join(BUILD, "installed-update-test")
DATA_TYPE = uuid.UUID("18443B15-07AB-4DAE-8991-EE8E8C72FF56").bytes_le
SECTOR = 512
failures = []


def check(ok, what):
    print(("PASS " if ok else "FAIL ") + what, flush=True)
    if not ok:
        failures.append(what)


def partitions(disk):
    """[(type, name, first sector, sectors)] of a GPT disk image"""
    with open(disk, "rb") as f:
        f.seek(SECTOR)
        header = f.read(92)
        lba, count, size = struct.unpack_from("<QII", header, 72)
        f.seek(lba * SECTOR)
        entries = f.read(count * size)
    out = []
    for at in range(0, len(entries), size):
        e = entries[at:at + size]
        if any(e[:16]):
            first, last = struct.unpack_from("<QQ", e, 32)
            out.append((e[:16], e[56:128].decode("utf-16-le").rstrip("\0"), first, last - first + 1))
    return out


def carve(disk, offset, size, volume):
    """A partition of the image into a sparse file of its own"""
    with open(disk, "rb") as src, open(volume, "wb") as dst:
        dst.truncate(size)
        src.seek(offset)
        for at in range(0, size, 1 << 20):
            block = src.read(min(1 << 20, size - at))
            if block.count(0) != len(block):
                dst.seek(at)
                dst.write(block)


def put_back(volume, disk, offset, size):
    """The blocks that differ, written over the partition: a volume that was in use, zeros included"""
    with open(volume, "rb") as src, open(disk, "r+b") as dst:
        for at in range(0, size, 1 << 20):
            block = src.read(min(1 << 20, size - at))
            dst.seek(offset + at)
            if dst.read(len(block)) != block:
                dst.seek(offset + at)
                dst.write(block)


def copy_into(source, disk, offset):
    """The blocks of 'source' that hold anything, so that both files stay sparse"""
    with open(source, "rb") as src, open(disk, "r+b") as dst:
        at = 0
        while True:
            block = src.read(1 << 20)
            if not block:
                return
            if block.count(0) != len(block):
                dst.seek(offset + at)
                dst.write(block)
            at += len(block)


class Machine:
    def __init__(self, disk, variables, code):
        self.log, self.pos = b"", 0
        self.q = subprocess.Popen(
            ["qemu-system-x86_64", "-M", "q35", "-cpu", "max", "-smp", "4", "-m", "2G",
             "-drive", f"if=pflash,format=raw,readonly=on,file={code}",
             "-drive", f"if=pflash,format=raw,file={variables}",
             "-vga", "std", "-nic", "none", "-display", "none", "-serial", "stdio",
             "-drive", f"if=none,id=d0,format=raw,file={disk}", "-device", "nvme,drive=d0,serial=INSTALLED0001"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)

    def expect(self, text, timeout=240):
        end = time.time() + timeout
        while True:
            at = self.log.find(text.encode(), self.pos)
            if at >= 0:
                self.pos = at + len(text)
                return True
            if time.time() > end or self.q.poll() is not None:
                return False
            if select.select([self.q.stdout], [], [], 0.2)[0]:
                self.log += os.read(self.q.stdout.fileno(), 65536)

    def line(self, text):
        for c in (text + "\n").encode():
            self.q.stdin.write(bytes([c]))
            self.q.stdin.flush()
            time.sleep(0.01)

    def login(self):
        if not self.expect("login: "):
            return False
        self.line("root")
        return self.expect("# ")

    def kill(self):
        self.q.kill()
        self.q.wait()
        self.keep()

    def keep(self):
        """The console of every start, one after the other: kept when a check fails"""
        with open(os.path.join(OUT, "all.console"), "ab") as f:
            f.write(self.log + b"\n======== end of this start ========\n")

    def shutdown(self):
        self.line("poweroff")
        try:
            self.q.wait(timeout=90)
        except subprocess.TimeoutExpired:
            self.q.kill()
            self.q.wait()
        self.keep()


def main():
    code, store = os.environ.get("OVMF_CODE"), os.environ.get("OVMF_VARS")
    if not code or not store:
        sys.exit("set OVMF_CODE and OVMF_VARS")
    os.makedirs(OUT, exist_ok=True)
    if os.path.exists(os.path.join(OUT, "all.console")):
        os.remove(os.path.join(OUT, "all.console"))
    host = tempfile.mkdtemp()
    disk, variables = os.path.join(OUT, "disk.img"), os.path.join(OUT, "vars.fd")
    installed = os.environ.get("INSTALLED_DISK")
    if installed:
        disk = installed
    else:
        test = os.path.join(host, "installwrite_test")
        subprocess.run(["make", "-s", "-C", os.path.join(ROOT, "tests/host"), "OUT=" + host, test], check=True)
        subprocess.run([test, os.path.join(BUILD, "system.upd"), disk], check=True)
    senfs_build = os.path.join(host, "senfs")
    subprocess.run(["make", "-s", "-C", os.path.join(ROOT, "senfs"), "tool", "BUILD=" + senfs_build], check=True)
    senfs = os.path.join(senfs_build, "senfs")

    _, _, first, sectors = next(p for p in partitions(disk) if p[0] == DATA_TYPE)
    volume = os.path.join(host, "data.vol")
    run = lambda *a: subprocess.run([senfs, *a], check=True, stdout=subprocess.DEVNULL)
    if installed:
        carve(disk, first * SECTOR, sectors * SECTOR, volume)
    else:
        run("mkfs", volume, "--create", str(sectors * SECTOR), "--label", "MeoOS")
    for n, version in enumerate(("999.0.1", "999.0.2", "999.0.3"), 1):
        image = os.path.join(host, f"{n}.upd")
        subprocess.run([sys.executable, os.path.join(HERE, "c3update.py"), "image", "--soc", "qemu-pc", "--key", KEY,
                        "--version", version, "-o", image, os.path.join(BUILD, "c3os.bin")], check=True)
        run("put", volume, image, f"/root/{n}.upd", "--parents")
    if installed:
        put_back(volume, disk, first * SECTOR, sectors * SECTOR)
    else:
        copy_into(volume, disk, first * SECTOR)
    shutil.copy(store, variables)

    def start():
        m = Machine(disk, variables, code)
        check(m.login(), "the installed disk starts to a shell")
        return m

    def apply(m, n):
        m.line(f"update apply /root/{n}.upd")
        check(m.expect("installed. Restart to try slot", 300), f"update {n} is written to the other slot")

    m = start()
    check(b"running system slot A" in m.log, "a fresh disk runs slot A")
    m.line("update wptest")
    check(m.expect("wptest: all writes refused", 60), "the updater cannot write outside the other slot and the state")
    apply(m, 1)
    m.line("reboot")
    check(m.expect("running system slot B") and m.expect("ON TRIAL", 10), "the next start tries slot B")
    check(m.expect("confirmed healthy", 240), "the new system is confirmed")
    m.shutdown()

    m = start()
    check(b"running system slot B" in m.log and b"ON TRIAL" not in m.log, "slot B stays")
    apply(m, 2)
    m.shutdown()
    for attempt in range(3):                            # dies before it can confirm
        m = Machine(disk, variables, code)
        check(m.expect("running system slot A") and m.expect("ON TRIAL", 10), f"trial start {attempt + 1} of 3")
        m.kill()
    m = start()
    check(b"running system slot B" in m.log and b"never confirmed healthy" in m.log, "then slot B is back")
    apply(m, 3)
    m.shutdown()
    slot_a = next(p for p in partitions(disk) if p[1] == "MeoOS system A")
    with open(disk, "r+b") as f:                        # one byte of the payload just written
        f.seek(slot_a[2] * SECTOR + 4096 + 100000)
        byte = f.read(1)
        f.seek(-1, os.SEEK_CUR)
        f.write(bytes([byte[0] ^ 1]))
    m = start()
    check(b"running system slot B" in m.log and b"failed verification at boot" in m.log,
          "a slot that does not verify is left at once")
    m.shutdown()

    if not failures:
        os.remove(os.path.join(OUT, "all.console"))
    shutil.rmtree(host)
    os.remove(disk)
    os.remove(variables)
    print(f"{len(failures)} failure(s)")
    sys.exit(1 if failures else 0)


main()
