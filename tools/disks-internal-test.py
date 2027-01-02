#!/usr/bin/env python3
"""Erasing internal disks from the Disks app in QEMU, on amd64 (docs/system/disks-design.md 6.3).

    make SOC=qemu-pc BUILD=build-de DISK_INTERNAL_ERASE=1 TEST=1 TESTS=1
    make SOC=qemu-pc BUILD=build-de-ro TEST=1 TESTS=1 APPS_FROM=build-de
    python3 tools/disks-internal-test.py build-de build-de-ro

Every disk is an image made here. Boots the first build with a virtio system disk, an NVMe disk laid out as
Windows does it, a SATA data disk and a SATA Linux disk, and drives the Disks app through the screen. Checks that
the second build holds no disk write code, that each missing or wrong confirmation changes nothing, that the two
erased disks hold one clean SenFS volume, that the other disk is byte-identical, and that the NVMe and SATA
drivers sent no command that changes a disk but write and flush. Exit status 1 if a check fails."""
import hashlib, os, re, shutil, struct, subprocess, sys, time, uuid, zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tests"))
os.environ["ARCH"] = "amd64"
from c3test.vm import Vm, TestFailure, wait_for          # noqa: E402

BUILD, PLAIN = (sys.argv[1:] + ["build-de", "build-de-ro"])[:2]
OUT = os.path.join(BUILD, "disks-internal-test")
MB = 1 << 20
ESP, MSR, BASIC, LINUX = ("c12a7328-f81f-11d2-ba4b-00a0c93ec93b", "e3c9e316-0b5c-4db8-817d-f92df00215ae",
                          "ebd0a0a2-b9e5-4433-87c0-68b6b72699c7", "0fc63daf-8483-4772-8e79-3d69d8477de4")
SENFS_TYPE = uuid.UUID("44b6b2ad-248e-46b3-a85b-3a7e77decae0").bytes_le
GUID = uuid.UUID("5e05d15c-0000-4000-8000-000000000001")        # of the Windows disk
ADMIN, PASSWORD = "adam", "c3os-secret"
WRITE_CODE = ["ns_write", "ns_flush", "port_write", "port_flush"]
failures = []


def check(ok, what):
    print(("PASS " if ok else "FAIL ") + what, flush=True)
    if not ok:
        failures.append(what)
    return ok


def gpt(disk, parts, guid=None):
    sectors = len(disk) // 512
    entries = bytearray(128 * 128)
    for i, (kind, first, count) in enumerate(parts):
        struct.pack_into("<16s16sQQQ", entries, 128 * i, uuid.UUID(kind).bytes_le, uuid.uuid4().bytes_le,
                         first, first + count - 1, 0)
    guid = (guid or uuid.uuid4()).bytes_le

    def header(this, other, array):
        def pack(crc):
            return struct.pack("<8sIIIIQQQQ16sQIII", b"EFI PART", 0x10000, 92, crc, 0, this, other, 34,
                               sectors - 34, guid, array, 128, 128, zlib.crc32(entries))
        return pack(zlib.crc32(pack(0)))

    disk[446:462] = struct.pack("<B3sB3sII", 0, b"\0\2\0", 0xEE, b"\xff\xff\xff", 1, sectors - 1)
    disk[510:512] = b"\x55\xaa"
    for lba, data in ((1, header(1, sectors - 1, 2)), (2, entries), (sectors - 33, entries),
                      (sectors - 1, header(sectors - 1, 1, sectors - 33))):
        disk[lba * 512:lba * 512 + len(data)] = data


def images():
    windows = bytearray(96 * MB)
    gpt(windows, [(ESP, 2048, 8192), (MSR, 10240, 2048), (BASIC, 12288, 65536)], GUID)
    windows[12288 * 512 + 3:12288 * 512 + 11] = b"NTFS    "
    data = bytearray(48 * MB)
    gpt(data, [(BASIC, 2048, 32768)])
    linux = bytearray(32 * MB)
    gpt(linux, [(LINUX, 2048, 32768)])
    linux[2048 * 512 + 1080:2048 * 512 + 1082] = b"\x53\xef"
    paths = []
    for name, content in (("windows", windows), ("data", data), ("linux", linux)):
        paths.append(os.path.abspath(os.path.join(OUT, name + ".img")))
        with open(paths[-1], "wb") as f:
            f.write(content)
    return paths


def digest(path):
    with open(path, "rb") as f:
        return hashlib.sha256(f.read()).hexdigest()


def symbols(build):
    out = subprocess.check_output(["x86_64-elf-nm", os.path.join(build, "c3os.elf")], text=True)
    return {line.split()[-1].split(".")[0] for line in out.splitlines()}


def extra(disks):
    args = []
    for i, path in enumerate(disks):
        args += ["-drive", f"if=none,id=x{i},format=raw,file={path}"]
    return args + ["-device", "nvme,drive=x0,serial=TESTSERIAL-WIN1",
                   "-device", "ide-hd,bus=ide.0,drive=x1,serial=TESTSERIAL-DAT2",
                   "-device", "ide-hd,bus=ide.1,drive=x2,serial=TESTSERIAL-LIN3"]


class Disks:
    """The Disks app on the screen."""

    def __init__(self, vm):
        self.vm = vm
        self.win = vm.launch("disks", timeout=60)
        time.sleep(3)
        vm.screendump("disks-opened")
        print("on screen:", [t.s for t in vm.texts()], flush=True)

    def shows(self, label, timeout=15.0):
        try:
            self.vm.wait_text(label, exact=False, timeout=timeout)
            return True
        except TestFailure:
            print("on screen:", sorted({t.s for t in self.vm.texts()}))
            return False

    def click(self, label, **kw):
        self.vm.click_text(label, timeout=30, **kw)
        time.sleep(1)

    def select(self, name):
        """A disk of the column, by its short name."""
        self.vm.click_text(name, timeout=30)
        time.sleep(1.5)

    def approve(self, serial=None):
        """Fill in the administrator's dialog."""
        time.sleep(2)
        self.vm.type(PASSWORD + "\n" + (serial + "\n" if serial else ""))     # the name is filled in
        time.sleep(3)

    def ask_erase(self):
        self.click("Erase...")
        self.click("Erase", nth=-1)

    def answer(self, key):
        """The question at the machine: keys count once none has been down for a second."""
        time.sleep(5)
        self.vm.screendump("confirm-" + key)
        self.vm.key(key)
        time.sleep(3)


def setup(vm):
    vm.boot(fresh_disk=True, timeout=300)
    vm.sh(f"useradd {ADMIN}", ok=True)
    mark = vm.mark()
    vm.send(f"passwd {ADMIN}\r")
    vm.expect("New password: ", 60, mark=mark)
    vm.send(PASSWORD + "\r")
    vm.expect("Retype new password: ", 60, mark=mark)
    vm.send(PASSWORD + "\r")
    vm.expect("updated successfully", 120, mark=mark)
    vm.sh(f"admin add {ADMIN}", ok=True)
    # the desktop is the administrator's, who has a password for its lock screen
    vm.sh("session logout", ok=True)
    wait_for(lambda: "none" in vm.sh("session")[1], 60, what="the login screen")
    # refused until the log out has closed the earlier session's programs
    wait_for(lambda: vm.sh(f"session login {ADMIN} -n")[0] == 0, 60, step=1, what="the administrator's desktop")
    vm.desktop_user = ADMIN
    time.sleep(3)


def erase_runs(vm, disks, before):
    setup(vm)
    app = Disks(vm)
    app.select("NVMe disk")
    app.ask_erase()
    time.sleep(2)
    vm.screendump("dialog")
    vm.type(PASSWORD + "\nXXXX\n")
    time.sleep(3)
    check("Erase this internal disk" not in vm.since(0) and digest(disks[0]) == before[0],
          "a wrong serial is not accepted")
    vm.key("esc")
    time.sleep(2)

    app.ask_erase()
    app.approve("win1")                             # any case of the letters
    app.answer("n")
    check(app.shows("Not approved") and digest(disks[0]) == before[0], "without Y at the machine nothing is written")

    for name, serial, what in (("NVMe disk", "WIN1", "the NVMe disk with Windows"), ("SATA disk", "DAT2", "the SATA data disk")):
        app.select(name)
        app.ask_erase()
        app.approve(serial)
        app.answer("y")
        check(app.shows("The disk was erased", timeout=300), what + " is erased")
        vm.screendump("erased-" + serial)

    mark = vm.mark()
    vm.send("poweroff\r")
    vm.wait_off(120)
    return mark


def senfs_clean(path):
    """The one partition of the erased disk, checked by the host tool."""
    with open(path, "rb") as f:
        disk = f.read()
    entry = disk[1024:1152]
    if entry[:16] != SENFS_TYPE:
        return False
    first, last = struct.unpack_from("<QQ", entry, 32)
    part = path + ".part"
    with open(part, "wb") as f:
        f.write(disk[first * 512:(last + 1) * 512])
    r = subprocess.run([os.path.join(ROOT, "senfs", "build", "senfs"), "check", part], capture_output=True, text=True)
    if r.returncode:
        print(r.stdout + r.stderr)
    os.remove(part)
    return r.returncode == 0


def commands(trace):
    with open(trace, errors="replace") as f:
        text = f.read()
    nvme = {int(x, 16) for x in re.findall(r"pci_nvme_io_cmd .*opc 0x([0-9a-f]+)", text)}
    admin = {int(x, 16) for x in re.findall(r"pci_nvme_admin_cmd .*opc 0x([0-9a-f]+)", text)}
    # from the kernel's first READ DMA EXT on: the firmware before it sends commands of its own
    sent = [int(x, 16) for x in re.findall(r"ide_bus_exec_cmd .*cmd 0x([0-9a-f]+)", text)]
    ata = set(sent[sent.index(0x25):]) if 0x25 in sent else set()
    ncq = "execute_ncq_command" in text
    return nvme, admin, ata, ncq


def identity_runs(vm, disks):
    """The boot loader's GUID names the Windows disk, which is not the system disk: it and every internal disk
    are refused."""
    vm.extra_args += ["-fw_cfg", "name=opt/c3os/boot-disk-guid,string=" + GUID.bytes_le.hex()]
    setup(vm)
    app = Disks(vm)
    app.select("NVMe disk")
    check(app.shows("identifier of the system disk"), "a disk with the booted GUID is refused")
    app.select("SATA disk 2")
    check(app.shows("is not certain"), "no internal disk is erased when the system disk is not certain")


def main():
    shutil.rmtree(OUT, ignore_errors=True)
    os.makedirs(OUT)
    check(set(WRITE_CODE) <= symbols(BUILD), "the build with the flags holds the write code")
    check(not set(WRITE_CODE) & symbols(PLAIN), "a build without the flags holds no disk write code")

    disks = images()
    before = [digest(d) for d in disks]
    trace = os.path.abspath(os.path.join(OUT, "trace.log"))
    vm = Vm(OUT, kernel=os.path.join(BUILD, "c3os.bin"))
    vm.extra_args = extra(disks) + ["-D", trace] + [a for e in ("pci_nvme_io_cmd", "pci_nvme_admin_cmd",
                                                              "ide_bus_exec_cmd", "execute_ncq_command_*")
                                                    for a in ("-trace", e)]
    try:
        erase_runs(vm, disks, before)
    finally:
        vm.stop()

    nvme, admin, ata, ncq = commands(trace)
    check(nvme == {0x00, 0x01, 0x02}, f"NVMe I/O commands are flush, write and read: {sorted(nvme)}")
    check(admin <= {0x01, 0x05, 0x06, 0x09}, f"NVMe admin commands change no disk: {sorted(admin)}")
    # IDENTIFY, SET FEATURES (the firmware's transfer mode), READ, WRITE and FLUSH CACHE EXT
    check({0x25, 0x35, 0xEA} <= ata <= {0x25, 0x35, 0xEA, 0xEC} and not ncq,
          f"ATA commands are identify, read, write and flush: {[hex(c) for c in sorted(ata)]}")
    check(senfs_clean(disks[0]), "the erased NVMe disk holds one clean SenFS volume")
    check(senfs_clean(disks[1]), "the erased SATA disk holds one clean SenFS volume")
    check(digest(disks[2]) == before[2], "the other disk is byte-identical")

    disks = images()
    before = [digest(d) for d in disks]
    vm = Vm(OUT, kernel=os.path.join(BUILD, "c3os.bin"), name="identity")
    vm.extra_args = extra(disks)
    try:
        identity_runs(vm, disks)
    finally:
        vm.stop()
    check([digest(d) for d in disks] == before, "the refused disks are byte-identical")

    for name in os.listdir(OUT):
        if name.endswith(".img") or (not failures and not name.startswith(("confirm", "dialog", "erased"))):
            os.remove(os.path.join(OUT, name))
    sys.exit(1 if failures else 0)


main()
