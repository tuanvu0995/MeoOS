#!/usr/bin/env python3
"""The internal disks of the amd64 port in QEMU (docs/drivers/internal-disks.md).

    tools/disks-qemu-test.py [build dir]       (default: build-amd64; needs `make SOC=qemu-pc` first)

Boots c3os.bin on q35 with no system disk and four internal disks: two NVMe (one laid out as Windows does it,
one empty with 4096-byte sectors) and two SATA (Linux, and a data disk). Checks what the boot log and the
"lsdisk" command say, and that no disk changed by one byte. Exit status 1 if a check fails."""
import hashlib, os, select, struct, subprocess, sys, time, uuid, zlib

BUILD = sys.argv[1] if len(sys.argv) > 1 else "build-amd64"
OUT = os.path.join(BUILD, "disks-test")
MB = 1 << 20
ESP, MSR, BASIC, LINUX = ("c12a7328-f81f-11d2-ba4b-00a0c93ec93b", "e3c9e316-0b5c-4db8-817d-f92df00215ae",
                          "ebd0a0a2-b9e5-4433-87c0-68b6b72699c7", "0fc63daf-8483-4772-8e79-3d69d8477de4")
failures = []


def check(ok, what):
    print(("PASS " if ok else "FAIL ") + what, flush=True)
    if not ok:
        failures.append(what)


def gpt(disk, parts):
    """A GPT of 512-byte sectors over the bytearray: parts is a list of (type, first sector, sectors)."""
    sectors = len(disk) // 512
    entries = bytearray(128 * 128)
    for i, (kind, first, count) in enumerate(parts):
        struct.pack_into("<16s16sQQQ", entries, 128 * i, uuid.UUID(kind).bytes_le, uuid.uuid4().bytes_le,
                         first, first + count - 1, 0)
    guid = uuid.uuid4().bytes_le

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


def fat16(disk, first):
    """An EFI system partition of 8192 sectors with EFI/Microsoft in it."""
    at = first * 512
    disk[at + 11:at + 24] = struct.pack("<HBHBHHBH", 512, 1, 1, 1, 512, 8192, 0xF8, 32)
    disk[at + 54:at + 62] = b"FAT16   "
    disk[at + 510:at + 512] = b"\x55\xaa"
    disk[at + 516:at + 518] = b"\xff\xff"
    for sector, name, cluster in ((33, b"EFI        ", 2), (65, b"MICROS~1   ", 3)):
        disk[at + sector * 512:at + sector * 512 + 32] = struct.pack("<11sB14sHI", name, 0x10, b"", cluster, 0)


def images():
    windows = bytearray(64 * MB)
    gpt(windows, [(ESP, 2048, 8192), (MSR, 10240, 2048), (BASIC, 12288, 65536)])
    fat16(windows, 2048)
    windows[12288 * 512 + 3:12288 * 512 + 11] = b"NTFS    "     # no readable root: that must lock, too
    linux = bytearray(32 * MB)
    gpt(linux, [(LINUX, 2048, 32768)])
    linux[2048 * 512 + 1080:2048 * 512 + 1082] = b"\x53\xef"
    data = bytearray(32 * MB)
    gpt(data, [(BASIC, 2048, 32768)])
    paths = []
    for name, content in (("windows", windows), ("empty", bytearray(32 * MB)), ("linux", linux), ("data", data)):
        paths.append(os.path.join(OUT, name + ".img"))
        with open(paths[-1], "wb") as f:
            f.write(content)
    return paths


def digest(path):
    with open(path, "rb") as f:
        return hashlib.sha256(f.read()).hexdigest()


class Machine:
    def __init__(self, disks):
        args = ["qemu-system-x86_64", "-M", "q35", "-cpu", "max", "-smp", "4", "-m", "2G",
                "-kernel", os.path.join(BUILD, "c3os.bin"), "-display", "none", "-serial", "stdio",
                "-nic", "none", "-no-reboot"]
        for i, path in enumerate(disks):
            args += ["-drive", f"if=none,id=d{i},format=raw,file={path}"]
        args += ["-device", "nvme,drive=d0,serial=TESTSERIAL-WIN1",
                 "-device", "nvme,id=n1,serial=TESTSERIAL-EMP2,drive=d1,logical_block_size=4096,physical_block_size=4096",
                 "-device", "ide-hd,bus=ide.0,drive=d2,serial=TESTSERIAL-LIN3", "-device", "ide-hd,bus=ide.1,drive=d3,serial=TESTSERIAL-DAT4"]
        self.log, self.pos = b"", 0
        self.q = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)

    def expect(self, text, timeout=180):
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


def listing(text, serial):
    """The lines of the disk whose serial ends in 'serial'."""
    lines = text.splitlines()
    if any("[disks] " in l for l in lines):     # the boot log: other lines of it come in between
        lines = [l.split("[disks] ")[-1] for l in lines if "[disks] " in l]
    for i, l in enumerate(lines):
        if l.startswith("disk") and l.endswith("serial ..." + serial):
            end = i + 1
            while end < len(lines) and lines[end].startswith("  "):
                end += 1
            return "\n".join(lines[i:end])
    return ""


def verify(text, where):
    for serial, words in (("WIN1", ["NVMe", "EFI system", "holds Windows boot files", "EFI/", "boot files: Windows Boot Manager no, BCD no",
                                    "Microsoft reserved", "NTFS", "NOT read completely",
                                    "LOCKED: [EFI partition]", "[not understood]"]),
                          ("EMP2", ["NVMe", "no partition table, whole disk: starts blank", "not locked"]),
                          ("LIN3", ["SATA", "Linux", "ext", "LOCKED: [Linux]"]),
                          ("DAT4", ["SATA", "basic data", "not locked"])):
        found = listing(text, serial) + "\n"
        missing = [w for w in words if w not in found]
        check(not missing, f"{where}: disk {serial}" + (f" lacks {missing}: {found!r}" if missing else ""))
    check("listing finished, 4 disks" in text, f"{where}: the listing is finished")
    check("TESTSERIAL" not in text, f"{where}: no full serial number is shown")


def main():
    os.makedirs(OUT, exist_ok=True)
    disks = images()
    before = [digest(d) for d in disks]
    m = Machine(disks)
    try:
        booted = m.expect("login: ")
        check(booted, "boot to the login prompt")
        m.pos = 0                           # the listing runs beside the login: typing now would split its lines
        check(m.expect("listing finished, 4 disks"), "the boot's listing ends")
        verify(m.log.decode("latin1").replace("\r", ""), "boot log")
        if booted:
            m.line("root")
        if booted and m.expect("# "):
            at = m.pos
            m.line("lsdisk; echo done-$((40+2))")
            check(m.expect("done-42", 60), "the lsdisk command ends")
            verify(m.log[at:m.pos].decode("latin1").replace("\r", ""), "command")
            m.line("poweroff")
            try:
                m.q.wait(60)
                check(True, "the machine switches off")
            except subprocess.TimeoutExpired:
                check(False, "the machine switches off")
    finally:
        if m.q.poll() is None:
            m.q.kill()
        m.q.wait()
    check("EXCEPTION" not in m.log.decode("latin1"), "no fault")
    check([digest(d) for d in disks] == before, "the disks are byte-identical")
    if failures:
        print(m.log.decode("latin1")[-600:])
        with open(os.path.join(OUT, "console.log"), "wb") as f:
            f.write(m.log)
    for d in disks:
        os.remove(d)
    sys.exit(1 if failures else 0)


main()
