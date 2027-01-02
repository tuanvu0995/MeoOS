#!/usr/bin/env python3
"""USB tests on QEMU: xHCI, hubs, keyboard and mouse, the system on a USB stick, the kernel log file.

    tools/usb-test.py [--amd64] [build dir]          (default: build-arm64, or build-amd64 with --amd64)

Boots the kernel of the build directory in headless QEMU machines that have an xHCI controller
(qemu-xhci; nec-usb-xhci with --amd64), one QEMU at a time, and drives MeoOS over the serial console:

  devices  keyboard, mouse and a disk behind a hub and behind a hub on that hub, with a virtio system
           disk: everything is enumerated, key presses and mouse motion reach the input ring, a keyboard
           plugged in later works, a hub pulled with its devices is removed cleanly
  stick    no virtio disk: the system lives on a stick-shaped image (GPT, EFI system partition with
           SENOS/KERNEL.LOG, MeoOS partition) behind two hubs; a file survives a clean power off; the
           kernel log is found in the log file of the image, and nothing else of the EFI system partition
           has changed
           then files are copied on it while a keyboard is plugged and pulled, and checked after a restart
  refused  a copy of the stick beside the stick (two disks with the same GPT disk GUID), and a stick whose
           partition entries fail their checksum: no USB disk is used and no byte is written
  others   two more USB disks, one with a foreign partition table and one that looks like a second MeoOS
           stick (found before ours, but with another disk GUID), are not changed by a single byte while
           the system runs from the stick whose GUID the kernel was given
  protect  write-protected media (a read-only drive): a second disk is listed as write protected; the system
           started from such a stick reports it, refuses writes, writes no kernel log, powers off, and the
           image is unchanged
  layout   the boot stick of docs/system/stick-layout.md (tools/mkgpt.py --disk-sectors, a 64 MB system partition and a reserved one,
           the data partition on the rest of a 123 GB disk, a SenFS volume made by the host tool): it is
           mounted, a new system partition leaves the data as it was; a data partition that is blank, damaged,
           from a newer SenFS, missing or there twice is not written to

Each case prints PASS or FAIL with the console lines that decided it; console logs and images are in
<build dir>/usb-test/. ACCEL=hvf in the environment runs on the host CPU (Apple Silicon). --amd64 runs the
same cases on the PC machine (qemu-system-x86_64 -M q35, emulated, the kernel started as c3os.bin).

Exit status: 0 only if every case passed; 1 if a case failed; 2 if the run could not be set up
("SETUP FAILED: <step>"). Needs qemu-system-aarch64 and python3; the kernel must be built already.
Uses no network port (the QEMU monitor is a socket file). Writes image files only. Builds the SenFS host
tool with the C compiler of this computer (HOSTCC, default cc; on a Mac set SDKROOT if it cannot link). See docs/drivers/usb.md."""
import atexit, hashlib, os, re, socket, struct, subprocess, sys, threading, time, uuid, zlib
import hostsdk  # noqa: F401  (SDKROOT on macOS)

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ARGS = [a for a in sys.argv[1:] if a != "--amd64"]
AMD64 = "--amd64" in sys.argv[1:]
BUILD = ARGS[0] if ARGS else ("build-amd64" if AMD64 else "build-arm64")
OUT = os.path.join(BUILD, "usb-test")
QEMU = os.environ.get("QEMU", "qemu-system-x86_64" if AMD64 else "qemu-system-aarch64")
HVF = os.environ.get("ACCEL") == "hvf" and not AMD64
# qemu-xhci offers MSI-X only, which MeoOS has not; a PC's controller offers MSI, as nec-usb-xhci does
XHCI = "nec-usb-xhci" if AMD64 else "qemu-xhci"
if AMD64:       # the PC: virtio devices on PCI, one core unless QEMU_SMP says otherwise
    KERNEL, VIRTIO, SMP = "c3os.bin", "pci", os.environ.get("QEMU_SMP", "1")
    MACH = ["-M", "q35", "-cpu", "max", "-m", "6G", "-vga", "none"]      # RAM above 4 GB: the kernel's heap reaches it
else:
    KERNEL, VIRTIO, SMP = "c3os.elf", "device", os.environ.get("QEMU_SMP", "2")
    MACH = (["-M", "virt,gic-version=3,highmem-ecam=off", "-accel", "hvf", "-cpu", "host"] if HVF
            else ["-M", "virt,gic-version=2,highmem-ecam=off", "-cpu", "cortex-a57"]) + ["-m", "256M", "-global", "virtio-mmio.force-legacy=false"]
PROMPT = r"root@meoos:[^#]*# "
SECTOR = 512
ESP_TYPE = uuid.UUID("c12a7328-f81f-11d2-ba4b-00a0c93ec93b")
C3OS_TYPE = uuid.UUID("18443b15-07ab-4dae-8991-ee8e8c72ff56")
LOG_BYTES = 1 << 20
FORMAT_BLANK = 1 << 48              # USB_C3OS_ATTR_FORMAT_BLANK in drivers/usb/usb.h
STICK_SECTORS = 240328704           # the 123 GB stick of docs/system/stick-layout.md

results = []
running = []        # QEMU processes that are still up; none may outlive the script

def log(msg):
    print(msg, flush=True)

def abort(step):
    log("\nSETUP FAILED: %s" % step)
    sys.exit(2)

@atexit.register
def stop_qemu():
    for p in running:
        if p.poll() is None:
            p.kill()

class Qemu:
    """One QEMU process with an xHCI controller and no network device; console on a pipe, monitor on a socket file."""
    def __init__(self, name, devices):
        self.buf = ""
        self.pos = 0
        self.logf = open(os.path.join(OUT, name + ".log"), "w")
        self.mon_path = os.path.join(OUT, name + ".mon")
        if os.path.exists(self.mon_path):
            os.unlink(self.mon_path)
        args = [QEMU, *MACH, "-smp", SMP, "-kernel", os.path.join(BUILD, KERNEL), "-device", "ramfb",
                "-device", "virtio-rng-" + VIRTIO,
                "-device", XHCI + ",id=xhci", *devices,
                "-display", "none", "-serial", "stdio", "-monitor", "unix:%s,server,nowait" % self.mon_path]
        try:
            self.p = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        except OSError as e:
            abort("cannot start QEMU (%s): %s" % (QEMU, e))
        running.append(self.p)
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        while True:
            b = self.p.stdout.read1(4096)
            if not b:
                break
            t = b.decode(errors="replace").replace("\r", "")
            self.buf += t
            self.logf.write(t); self.logf.flush()

    def expect(self, pattern, timeout=60):
        end = time.time() + timeout
        while True:
            m = re.search(pattern, self.buf[self.pos:])
            if m:
                self.pos += m.end()
                return m
            if time.time() > end or self.p.poll() is not None:
                return None
            time.sleep(0.05)

    def send(self, line):
        self.p.stdin.write(line.encode() + b"\r"); self.p.stdin.flush()

    def login(self, timeout=180):
        if not self.expect(r"login: ", timeout):
            abort("no login prompt")
        time.sleep(0.5)
        self.send("root")
        if not self.expect(PROMPT, 30):
            abort("no shell prompt after the login")

    def cmd(self, line, timeout=30):
        """Run a shell command; returns (exit status, its output)."""
        start = len(self.buf)
        self.pos = start
        self.send(line + "; echo __rc=$?")
        m = self.expect(r"__rc=(-?\d+)", timeout)
        self.expect(PROMPT, 5)
        return (int(m.group(1)) if m else None), self.buf[start:]

    def monitor(self, command):
        """One command to the QEMU monitor (plug, unplug, press a key)."""
        s = socket.socket(socket.AF_UNIX)
        s.settimeout(5)
        s.connect(self.mon_path)
        time.sleep(0.1)
        s.sendall(command.encode() + b"\n")
        time.sleep(0.3)
        s.close()

    def wait_exit(self, timeout=60):
        try:
            self.p.wait(timeout)
            return True
        except subprocess.TimeoutExpired:
            return False

    def quit(self):
        if self.p.poll() is None:
            self.p.kill()
            self.p.wait()
        self.logf.close()

def lines(text, *needles):
    seen = []
    for l in text.split("\n"):
        l = l.strip()
        if l and any(n in l for n in needles) and "__rc" not in l and "; echo" not in l and l not in seen:
            seen.append(l)
    return seen

def case(tag, title, ok, evidence=()):
    results.append((tag, title, ok))
    log("%s  (%s) %s" % ("PASS" if ok else "FAIL", tag, title))
    for l in evidence:
        log("        | " + l)

# ---- image files ----
def fat32_with_log(sectors):
    """A FAT32 volume of that many sectors holding one file, SENOS/KERNEL.LOG, of LOG_BYTES zero bytes in
    one run of clusters. Returns (volume bytes, first sector of the file inside the volume)."""
    spc, reserved, nfats = 1, 32, 2
    fatsz = (sectors // spc * 4 + SECTOR - 1) // SECTOR + 1
    data = reserved + nfats * fatsz
    bpb = bytearray(SECTOR)
    bpb[0:3] = b"\xeb\x58\x90"; bpb[3:11] = b"MSWIN4.1"
    struct.pack_into("<HBHBHHBHHHII", bpb, 11, SECTOR, spc, reserved, nfats, 0, 0, 0xf8, 0, 63, 255, 0, sectors)
    struct.pack_into("<IHHIHH", bpb, 36, fatsz, 0, 0, 2, 1, 6)
    bpb[66] = 0x29; bpb[71:82] = b"SENOS ESP  "; bpb[82:90] = b"FAT32   "; bpb[510:512] = b"\x55\xaa"
    nlog = LOG_BYTES // (spc * SECTOR)
    fat = [0x0ffffff8, 0x0fffffff, 0x0fffffff, 0x0fffffff]            # media, reserved, root (2), SENOS (3)
    fat += [c + 1 for c in range(4, 4 + nlog - 1)] + [0x0fffffff]     # KERNEL.LOG: clusters 4 .. 4 + nlog - 1
    fatb = struct.pack("<%dI" % len(fat), *fat).ljust(fatsz * SECTOR, b"\0")
    def dirent(name, attr, cluster, size):
        return struct.pack("<11sBBBHHHHHHHI", name, attr, 0, 0, 0, 0x5c21, 0x5c21, cluster >> 16, 0, 0x5c21, cluster & 0xffff, size)
    root = dirent(b"SENOS      ", 0x10, 3, 0).ljust(spc * SECTOR, b"\0")
    meoos = (dirent(b".          ", 0x10, 3, 0) + dirent(b"..         ", 0x10, 0, 0) +
             dirent(b"KERNEL  LOG", 0x20, 4, LOG_BYTES)).ljust(spc * SECTOR, b"\0")
    vol = bytearray(sectors * SECTOR)
    vol[0:SECTOR] = bpb
    vol[6 * SECTOR:7 * SECTOR] = bpb                                    # backup boot sector
    for k in range(nfats):
        o = (reserved + k * fatsz) * SECTOR
        vol[o:o + len(fatb)] = fatb
    vol[data * SECTOR:data * SECTOR + len(root)] = root
    o = (data + spc) * SECTOR
    vol[o:o + len(meoos)] = meoos
    return bytes(vol), data + 2 * spc

def gpt_image(path, parts, size_mb, attributes=FORMAT_BLANK):
    """A GPT disk image. parts: (type GUID, sectors, content bytes or None). Returns (disk GUID, [first sector]).
    attributes: of the MeoOS partitions; by default they may be formatted when blank, as tools/mkgpt.py marks an
    empty one."""
    total = size_mb * 2048
    first, starts, entries = 2048, [], b""
    for ptype, n, _ in parts:
        starts.append(first)
        entries += struct.pack("<16s16sQQQ72s", ptype.bytes_le, uuid.uuid4().bytes_le, first, first + n - 1,
                               attributes if ptype == C3OS_TYPE else 0, "part".encode("utf-16-le"))
        first = (first + n + 2047) // 2048 * 2048
    if first + 34 > total:
        abort("gpt_image: the partitions do not fit in %d MB" % size_mb)
    entries = entries.ljust(128 * 128, b"\0")
    guid, crc = uuid.uuid4(), zlib.crc32(entries)
    def header(this, other, entries_lba):
        def pack(c):
            return struct.pack("<8sIIIIQQQQ16sQIII", b"EFI PART", 0x10000, 92, c, 0, this, other, 34, total - 34,
                               guid.bytes_le, entries_lba, 128, 128, crc)
        return pack(zlib.crc32(pack(0))).ljust(SECTOR, b"\0")
    mbr = bytearray(SECTOR)
    mbr[446:462] = struct.pack("<B3sB3sII", 0, b"\0\x02\0", 0xEE, b"\xff\xff\xff", 1, total - 1)
    mbr[510:512] = b"\x55\xaa"
    with open(path, "wb") as f:
        f.truncate(total * SECTOR)
        f.write(bytes(mbr) + header(1, total - 1, 2) + entries)
        for (_, _, content), start in zip(parts, starts):
            if content:
                f.seek(start * SECTOR); f.write(content)
        f.seek((total - 33) * SECTOR)
        f.write(entries + header(total - 1, 1, total - 33))
    return guid, starts

def sha(path, start=0, length=None):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        f.seek(start)
        left = os.path.getsize(path) - start if length is None else length
        while left > 0:
            b = f.read(min(left, 1 << 20))
            if not b:
                break
            h.update(b); left -= len(b)
    return h.hexdigest()

def usb_disk(tag, path, port, readonly=False):
    drive = "file=%s,if=none,format=raw,id=%s" % (path, tag) + (",readonly=on" if readonly else "")
    return ["-drive", drive, "-device", "usb-storage,drive=%s,bus=xhci.0,port=%s,id=dev%s" % (tag, port, tag)]

# ---- the boot stick of docs/system/stick-layout.md ----
def tool(*args):
    r = subprocess.run(args, capture_output=True, text=True)
    if r.returncode:
        abort("%s: %s" % (" ".join(args), (r.stderr or r.stdout).strip()[-400:]))
    return r.stdout

def build_senfs():
    build = os.path.abspath(os.path.join(OUT, "senfs"))
    cc = ["HOSTCC=" + os.environ["HOSTCC"]] if "HOSTCC" in os.environ else []
    tool("make", "-C", "senfs", "tool", "BUILD=" + build, *cc)
    return os.path.join(build, "senfs")

def pc_stick(path, senfs, sectors, esp_mb, ids, volume=True, system_mb=0):
    """An image made by the tools of the project. Returns (first sector, sector count) of the data partition."""
    layout = [sys.executable, "tools/mkgpt.py", "--disk-sectors", str(sectors), "--esp-mb", str(esp_mb),
              "--system-mb", str(system_mb)]
    first, count = map(int, tool(*layout, "--layout").split())
    data = path + ".data"
    if os.path.exists(data):
        os.unlink(data)
    if volume:
        tool(senfs, "mkfs", data, "--create", "%dK" % (count // 2), "--label", "MeoOS")
    tool(*layout, "-o", path, "--ids", ids, *(["--volume", data] if volume else []))
    tool(sys.executable, "tools/mkesp.py", path, "SENOS/KERNEL.LOG=zero:%d" % (LOG_BYTES // 1024))
    if volume:
        os.unlink(data)
    return first, count

def disk_guid(path):
    with open(path, "rb") as f:
        f.seek(SECTOR + 56)
        return f.read(16)

def read_at(path, sector, count):
    with open(path, "rb") as f:
        f.seek(sector * SECTOR)
        return f.read(count * SECTOR)

def crc32c(data):
    c = 0xffffffff
    for b in data:
        c ^= b
        for _ in range(8):
            c = c >> 1 ^ (0x82f63b78 if c & 1 else 0)
    return c ^ 0xffffffff

def change_superblocks(path, first, count, change):
    """change(block) on every superblock of the volume in that partition; the checksum is set again."""
    middle, found = count // 8 // 2, 0
    with open(path, "r+b") as f:
        for block in [1, 2, 3, 4, middle, middle + 1, middle + 2, middle + 3]:
            f.seek(first * SECTOR + block * 4096)
            sb = bytearray(f.read(4096))
            if sb[:8] != b"SenFS sb":
                continue
            change(sb)
            struct.pack_into("<I", sb, 8, crc32c(sb[12:]))
            f.seek(first * SECTOR + block * 4096); f.write(sb)
            found += 1
    if not found:
        abort("no superblock in " + path)

def boot_stick(name, path, commands=(), extra=(), shot=False):
    """One start from the image as from the boot disk; returns the console text of the start and of the commands."""
    q = Qemu(name, ["-fw_cfg", "name=opt/c3os/boot-disk-guid,string=" + disk_guid(path).hex(),
                    *usb_disk("stick", path, "1"), *extra])
    q.login()
    boot = q.buf
    out = [q.cmd(c) for c in commands]
    if shot:                                            # to be looked at: the login screen of this state
        time.sleep(2)
        q.monitor("screendump " + os.path.abspath(os.path.join(OUT, name + ".ppm")))
        time.sleep(1)
    q.send("poweroff"); q.wait_exit(60); q.quit()
    return boot, out

def layout_cases():
    senfs = build_senfs()
    img = lambda n: os.path.join(OUT, n)
    ids = img("ids.json")
    if os.path.exists(ids):
        os.unlink(ids)

    full = img("pc-full.img")
    first, count = pc_stick(full, senfs, STICK_SECTORS, 64, ids, system_mb=4032)
    boot, out = boot_stick("layout-1", full, ["df", "echo kept-across-images > /root/layout.txt && sync"])
    case("layout", "the data partition of a full-size stick is mounted and written",
         (first, count) == (8390656, 231936000) and "MeoOS partition at sector %d, %d MB" % (first, count // 2048) in boot
         and "formatting" not in boot and out[0][0] == 0 and out[1][0] == 0,
         lines(boot, "MeoOS partition", "[fs]") + lines(out[0][1], " /"))

    new = img("pc-new.img")                             # the next image for the same stick: same GUIDs, no volume
    pc_stick(new, senfs, STICK_SECTORS, 64, ids, volume=False, system_mb=4032)
    same = read_at(new, 0, 34) == read_at(full, 0, 34)
    with open(new, "rb") as src, open(full, "r+b") as dst:      # what an update writes: the system partition
        src.seek(2048 * SECTOR); dst.seek(2048 * SECTOR)
        for _ in range(64):                             # its 64 MB
            dst.write(src.read(1 << 20))
    boot, out = boot_stick("layout-2", full, ["cat /root/layout.txt"])
    case("update", "a new system partition has the same table, and the files of the data partition are there after it",
         same and out[0][0] == 0 and "kept-across-images" in out[0][1], lines(out[0][1], "kept"))
    os.unlink(new)
    os.unlink(full)

    # a small disk is enough for the states of the data partition that must not be written to
    small = 2 * 1024 * 2048
    def untouched(tag, title, path, first, count, expect, commands=(), shot=False, extra=()):
        before = (sha(path, 0, 34 * SECTOR), sha(path, first * SECTOR, count * SECTOR))
        boot, out = boot_stick(tag, path, ["service", *commands], extra, shot)
        after = (sha(path, 0, 34 * SECTOR), sha(path, first * SECTOR, count * SECTOR))
        sshd = [l for l in out[0][1].split("\n") if l.strip().startswith("sshd")]
        # The ARM64 QEMU machine falls back to a RAM disk when it has no system disk, which it formats
        formatted = re.findall(r"formatting (\d+) MB", boot)
        ramdisk = "the root filesystem is a RAM disk" in boot
        case(tag, title, after == before and expect in boot and formatted == (["4"] if ramdisk else [])
             and not any("running" in l or "listening" in l for l in sshd),
             lines(boot, "[fs]", "[blk]", "no data disk") + sshd)
        return boot, out

    path = img("pc-blank.img")
    first, count = pc_stick(path, senfs, small, 64, ids, volume=False)
    gpt_image(img("foreign.img"), [(uuid.uuid4(), 32 * 2048, b"not ours " * 1000)], 40)
    foreign = sha(img("foreign.img"))
    untouched("blank", "a blank data partition of a boot stick is not formatted", path, first, count,
              "the data partition is blank", shot=True, extra=usb_disk("foreign", img("foreign.img"), "2"))
    case("blankother", "another disk beside that stick is not written either", sha(img("foreign.img")) == foreign, [])

    path = img("pc-damaged.img")
    first, count = pc_stick(path, senfs, small, 64, ids)
    with open(path, "r+b") as f:                        # both groups of superblock slots overwritten
        for block in (1, count // 8 // 2):
            f.seek(first * SECTOR + block * 4096); f.write(b"\x5a" * 4 * 4096)
    untouched("damaged", "a data partition with its superblocks lost is not written", path, first, count,
              "It was NOT changed")

    path = img("pc-newer.img")
    first, count = pc_stick(path, senfs, small, 64, ids)
    change_superblocks(path, first, count, lambda sb: struct.pack_into("<Q", sb, 40, 1 << 40))   # incompat
    untouched("newer", "a volume with a feature this system must know is not mounted and not written", path, first,
              count, "a newer version than this system understands")

    path = img("pc-newer-ro.img")
    first, count = pc_stick(path, senfs, small, 64, ids)
    boot_stick("newerro-first", path)                   # the accounts exist, as on a volume that has been in use
    change_superblocks(path, first, count, lambda sb: struct.pack_into("<Q", sb, 32, 2 | 1 << 40))  # ro_compat
    boot, out = untouched("newerro", "a volume with a feature this system may only read is not written", path, first,
                          count, "", ["echo x > /root/x"])
    case("readonly", "writing to that volume fails", out[1][0] not in (0, None), lines(out[1][1], "x:", "read"))

    for tag, title, parts, expect in (
            ("nodata", "a boot disk without a data partition", [], "has no MeoOS data partition"),
            ("twodata", "a boot disk with two data partitions", [(C3OS_TYPE, 64 * 2048, None)] * 2,
             "more than one MeoOS data partition")):
        path = img("pc-%s.img" % tag)
        gpt_image(path, [(ESP_TYPE, 64 * 2048, None), *parts], 250, attributes=FORMAT_BLANK)
        tool(sys.executable, "tools/mkesp.py", path, "SENOS/KERNEL.LOG=zero:%d" % (LOG_BYTES // 1024))
        data = (2048 + 64 * 2048, (250 - 65) * 2048)
        untouched(tag, title + " is not used for files and not written", path, *data, expect, shot=tag == "nodata")

# ---- a stick pulled while the system uses it ----
PULL_S = 5          # the removal must be reported, and USB be usable again, within this
def pull_cases():
    """The system disk pulled while it is written, read and idle, on a root port and behind a hub. The drive is
    throttled, so a transfer is under way at the pull: the case that a controller never completes."""
    esp_sectors = 64 * 2048
    esp, _ = fat32_with_log(esp_sectors)
    path = os.path.join(OUT, "pull.img")
    guid, _ = gpt_image(path, [(ESP_TYPE, esp_sectors, esp), (C3OS_TYPE, 128 * 2048, None)], 200)
    ids = ["-fw_cfg", "name=opt/c3os/boot-disk-guid,string=" + guid.bytes_le.hex()]
    def stick(port, slow=""):
        hub = ["-device", "usb-hub,bus=xhci.0,port=1,id=h1"] if "." in port else []
        args = usb_disk("stick", path, port)
        args[1] += slow
        return [*ids, *hub, *args]
    q = Qemu("pull-prepare", stick("2"))
    q.login()
    rc, _ = q.cmd("dd if=/dev/urandom of=/root/big bs=65536 count=256 && sync", 180)
    q.send("poweroff")
    q.wait_exit(60)
    q.quit()
    if rc != 0:
        abort("pull_cases: cannot write the file that is read back")
    for where, port in (("root port", "2"), ("behind a hub", "1.2")):
        for what, command, slow in (
                ("written", "dd if=/dev/zero of=/root/out bs=65536 count=256; sync", ",throttling.bps-write=1048576"),
                ("read", "cat /root/big > /dev/null", ",throttling.bps-read=2097152"),
                ("idle", None, "")):
            q = Qemu("pull-%s-%s" % (what, port), stick(port, slow))
            q.login()
            time.sleep(2)
            if command:
                q.send(command)
                time.sleep(2)
            q.pos = len(q.buf)
            start, began = len(q.buf), time.time()
            q.monitor("device_del devstick")
            gone = q.expect(r"port [0-9.]+: [0-9a-f:]+ removed", 90) is not None
            removed = time.time() - began
            if command:
                q.expect(PROMPT, 90)
            answered = time.time()
            rc, usb = q.cmd("lsusb", 90)
            answered = time.time() - answered
            case("pull", "the stick on a %s pulled while %s: removal reported after %.1f s, lsusb answers in %.1f s"
                 % (where, "it is " + what if command else "idle", removed, answered),
                 # a write under way fails as "no such device", not as an I/O error: a file system then stops
                 gone and removed < PULL_S and answered < PULL_S and rc == 0
                 and (what != "written" or "/root/out: No such device" in q.buf[start:]),
                 lines(q.buf[start:], "[usb]", "/root/out"))
            q.quit()
    os.unlink(path)

def main():
    os.chdir(ROOT)
    os.makedirs(OUT, exist_ok=True)
    if not os.path.exists(os.path.join(BUILD, KERNEL)):
        abort("no kernel in %s: build it first (make SOC=%s BUILD=%s)" % (BUILD, "qemu-pc" if AMD64 else "qemu-virt", BUILD))
    img = lambda n: os.path.join(OUT, n)
    if os.environ.get("USB_CASES") == "pull":
        pull_cases()
        summary()

    # ---- devices behind hubs, virtio system disk ----
    for n in ("sys.img", "plain.img"):
        with open(img(n), "wb") as f:
            f.truncate(256 << 20 if n == "sys.img" else 32 << 20)
    q = Qemu("devices", ["-drive", "file=%s,if=none,format=raw,id=hd0" % img("sys.img"), "-device", "virtio-blk-%s,drive=hd0" % VIRTIO,
                         "-device", "usb-hub,bus=xhci.0,port=1,id=h1", "-device", "usb-kbd,bus=xhci.0,port=1.1,id=kb",
                         "-device", "usb-mouse,bus=xhci.0,port=1.2,id=ms", "-device", "usb-hub,bus=xhci.0,port=1.3,id=h2",
                         *usb_disk("plain", img("plain.img"), "1.3.4")])
    q.login()
    boot = q.buf
    rc, text = q.cmd("lsusb")
    found = lines(text, "controller")
    case("enumerate", "hub, hub on a hub, keyboard, mouse and disk are found",
         rc == 0 and len(found) == 5 and sum("hub" in l for l in found) == 2 and ": keyboard" in boot and ": mouse" in boot and ": disk " in boot
         and "gave up" not in boot, lines(boot, "[usb]") + found)
    rc, before = q.cmd("inputstat")
    time.sleep(6)       # past the busy rhythm of a controller that is polled: the first report comes to an idle one
    for key in ("a", "b", "shift-c"):
        q.monitor("sendkey " + key)
    q.monitor("mouse_move 30 20")
    q.monitor("mouse_button 1"); q.monitor("mouse_button 0")
    time.sleep(1)
    rc, after = q.cmd("inputstat")
    depth = lambda t: int((re.search(r"driver ring: max depth (\d+)", t) or [0, -1])[1])
    lost = lambda t: int((re.search(r"releases lost (\d+)", t) or [0, -1])[1])
    case("input", "key presses and mouse events reach the input ring, no release is lost",
         depth(before) == 0 and depth(after) >= 1 and lost(after) == 0, lines(after, "driver ring"))
    q.pos = len(q.buf)
    q.monitor("device_add usb-kbd,bus=xhci.0,port=1.3.1,id=kb2")
    ok_plug = q.expect(r"port \d+\.3\.1: keyboard", 20) is not None
    q.pos = len(q.buf)
    start = len(q.buf)
    q.monitor("device_del h2")
    ok_pull = q.expect(r"port \d+\.3: [0-9a-f:]+ removed", 20) is not None
    time.sleep(1)
    rc, text = q.cmd("lsusb")
    left = lines(text, "controller")
    case("hotplug", "a keyboard plugged into the second hub works; pulling that hub removes it and what is on it",
         ok_plug and ok_pull and len(left) == 3 and q.buf[start:].count("removed") == 3, lines(q.buf[start:], "removed") + left)
    q.quit()

    # ---- the system on a stick behind two hubs, with a log file; two more disks that are not ours ----
    esp_sectors = 64 * 2048
    esp, log_first = fat32_with_log(esp_sectors)
    guid, starts = gpt_image(img("stick.img"), [(ESP_TYPE, esp_sectors, esp), (C3OS_TYPE, 256 * 2048, None)], 330)
    gpt_image(img("other-c3os.img"), [(ESP_TYPE, esp_sectors, esp), (C3OS_TYPE, 64 * 2048, None)], 140)
    gpt_image(img("foreign.img"), [(uuid.uuid4(), 32 * 2048, b"not ours " * 1000)], 40)
    esp_off, log_off = starts[0] * SECTOR, (starts[0] + log_first) * SECTOR
    esp_before = (sha(img("stick.img"), esp_off, log_off - esp_off), sha(img("stick.img"), log_off + LOG_BYTES, esp_off + esp_sectors * SECTOR - log_off - LOG_BYTES))
    others_before = (sha(img("other-c3os.img")), sha(img("foreign.img")))
    # the stick's GPT disk GUID reaches the kernel as a UEFI loader would pass it
    stick = ["-fw_cfg", "name=opt/c3os/boot-disk-guid,string=" + guid.bytes_le.hex(),
             "-device", "usb-hub,bus=xhci.0,port=1,id=h1", "-device", "usb-hub,bus=xhci.0,port=1.2,id=h2",
             *usb_disk("stick", img("stick.img"), "1.2.3"), "-device", "usb-kbd,bus=xhci.0,port=1.1",
             *usb_disk("other", img("other-c3os.img"), "2"), *usb_disk("foreign", img("foreign.img"), "3")]
    q = Qemu("stick-1", stick)
    q.login()
    boot = q.buf
    rc, text = q.cmd("df")
    case("root", "the system runs from the MeoOS partition of the stick behind two hubs",
         re.search(r"the system disk is (a|the) USB disk", boot) is not None and "MeoOS partition at sector %d, 256 MB" % starts[1] in boot and rc == 0,
         lines(boot, "[blk]", "MeoOS partition", "[fs]") + lines(text, " /"))
    case("logfile", "the log file on the stick is found and accepted", "kernel log goes to SENOS/KERNEL.LOG" in boot, lines(boot, "KERNEL.LOG"))
    rc, _ = q.cmd("echo kept-on-the-stick > /root/usb-test.txt && sync")
    rc2, _ = q.cmd("echo usb-test-marker-line > /dev/kmsg", 10)
    time.sleep(3)                                                       # the log is written about once a second
    q.send("poweroff")
    off = q.wait_exit(60)
    q.quit()
    case("poweroff", "the system powers off with its disk on USB", rc == 0 and off, [])

    q = Qemu("stick-2", stick)
    q.login()
    rc, text = q.cmd("cat /root/usb-test.txt")
    case("persist", "a file written before the power off is there after the next start", rc == 0 and "kept-on-the-stick" in text, lines(text, "kept"))

    # ---- the stick is written while a keyboard comes and goes, often in the middle of its enumeration ----
    rc, text = q.cmd("dd if=/dev/urandom of=/root/big bs=65536 count=256 && sha256sum /root/big", 180)
    want = re.search(r"\b[0-9a-f]{64}\b", text)
    began = time.time()
    start = len(q.buf)
    plugs, copied = 0, None
    while plugs < 20 and time.time() < began + 600:                     # copy again until there were enough plugs
        q.pos = len(q.buf)
        q.send("for r in 1 2 3 4 5 6 7 8 9 0; do for i in 1 2 3 4; do cp /root/big /root/big$i && sync || break 2; done; done; echo __copied=$?")
        copied = None
        end = time.time() + 300
        while not copied and time.time() < end:
            if plugs < 20:
                q.monitor("device_add usb-kbd,bus=xhci.0,port=1.3,id=flap")
                time.sleep((0, 0.05, 0.12, 0.5)[plugs % 4])
                q.monitor("device_del flap")
                time.sleep(0.2)
                plugs += 1
            copied = q.expect(r"__copied=(\d+)", 0)
        if not copied or copied.group(1) != "0":
            break
    q.expect(PROMPT, 5)
    # a kernel built with USB_TEST_ABORT=1 never starts one Disable Slot: it has to be aborted, and nothing else may fail
    aborting = os.environ.get("USB_TEST_ABORT") == "1"
    trouble = r"I/O|disabled|disk .*removed" + ("" if aborting else "|timed out|does not stop")
    bad = [l for l in lines(q.buf[start:], "I/O", "[usb]", "[blk]") if re.search(trouble, l)]
    if aborting and not ("was aborted" in q.buf and "does not stop, its memory" in q.buf):
        bad.append("no command was aborted")
    q.send("poweroff")
    q.wait_exit(60)
    q.quit()
    q = Qemu("stick-3", stick)                                          # the copies are read from the stick, not from memory
    q.login()
    rc2, text = q.cmd("sha256sum /root/big1 /root/big2 /root/big3 /root/big4", 180)
    same = want and len(re.findall(r"\b%s\b" % want.group(0), text)) == 4
    want_irq = ("no interrupt, polling" if os.environ.get("USB_NO_IRQ") == "1" else
                "MSI interrupt" if AMD64 and os.environ.get("MSI") != "0" else "INTx interrupt")
    case("interrupt", "the controller is given: " + want_irq, want_irq in q.buf, lines(q.buf, "interrupt"))
    rc3, usb = q.cmd("lsusb")
    waited = re.search(r"transfers waited for: (\d+), (\d+) us spinning, (\d+) us in (\d+) sleeps", usb)
    case("waits", "lsusb counts the transfers waited for, and no interrupt was found missing",
         rc3 == 0 and bool(waited) and int(waited.group(1)) > 0 and "interrupt lost" not in usb
         and "without their interrupt" not in q.buf, lines(usb, "transfers waited") + lines(q.buf, "without their"))
    case("busy-plug", "files copied on the stick while a keyboard is plugged and pulled %d times are intact" % plugs,
         copied is not None and copied.group(1) == "0" and rc2 == 0 and bool(same) and plugs >= 20 and not bad,
         bad[:8] + lines(text, "/root/big"))
    q.send("poweroff")
    q.wait_exit(60)
    q.quit()

    with open(img("stick.img"), "rb") as f:
        f.seek(log_off)
        logfile = f.read(LOG_BYTES)
    text = logfile.split(b"\0", 1)[0].decode(errors="replace")
    case("logtext", "the kernel log of the last start is in SENOS/KERNEL.LOG, as text that ends at the first zero byte",
         "MeoOS" in text and "[usb]" in text and "kernel log goes to SENOS/KERNEL.LOG" in text and re.search(r"^\[ *\d+\.\d{3}\] ", text, re.M) is not None,
         text.split("\n")[:4] + ["... %d lines, %d bytes" % (text.count("\n"), len(text))])
    esp_after = (sha(img("stick.img"), esp_off, log_off - esp_off), sha(img("stick.img"), log_off + LOG_BYTES, esp_off + esp_sectors * SECTOR - log_off - LOG_BYTES))
    case("espintact", "nothing of the EFI system partition outside the log file's own sectors has changed", esp_after == esp_before, [])
    others_after = (sha(img("other-c3os.img")), sha(img("foreign.img")))
    case("others", "the other two USB disks are unchanged, byte for byte", others_after == others_before,
         ["second MeoOS stick: %s" % others_after[0][:16], "foreign partition table: %s" % others_after[1][:16]])

    # ---- sticks that must be refused: nothing may be used, nothing written ----
    import shutil
    shutil.copyfile(img("stick.img"), img("copy.img"))                 # same GPT disk GUID as the stick
    both = (sha(img("stick.img")), sha(img("copy.img")))
    q = Qemu("copies", ["-fw_cfg", "name=opt/c3os/boot-disk-guid,string=" + guid.bytes_le.hex(),
                        *usb_disk("stick", img("stick.img"), "1"), *usb_disk("copy", img("copy.img"), "2")])
    q.login()
    boot = q.buf
    q.send("poweroff"); q.wait_exit(60); q.quit()
    case("copies", "with a copy of the stick plugged in (same disk GUID) no USB disk is used and none is written",
         "more than one USB disk has the GPT disk GUID" in boot and "the system disk is" not in boot and "KERNEL.LOG" not in boot
         and (sha(img("stick.img")), sha(img("copy.img"))) == both, lines(boot, "more than one", "[blk]"))

    bad_guid, _ = gpt_image(img("badgpt.img"), [(ESP_TYPE, esp_sectors, esp), (C3OS_TYPE, 64 * 2048, None)], 140)
    with open(img("badgpt.img"), "r+b") as f:                           # one byte of the entry array: its checksum no longer fits
        f.seek(2 * SECTOR + 100); b = f.read(1); f.seek(2 * SECTOR + 100); f.write(bytes([b[0] ^ 1]))
    bad = sha(img("badgpt.img"))
    q = Qemu("badgpt", ["-fw_cfg", "name=opt/c3os/boot-disk-guid,string=" + bad_guid.bytes_le.hex(), *usb_disk("bad", img("badgpt.img"), "1")])
    q.login()
    boot = q.buf
    q.send("poweroff"); q.wait_exit(60); q.quit()
    case("badtable", "a stick whose partition entries fail their checksum is not used and not written",
         "the system disk is" not in boot and "KERNEL.LOG" not in boot and sha(img("badgpt.img")) == bad, lines(boot, "[blk]"))

    # ---- write protection: the medium refuses writes and says so in its MODE SENSE header ----
    wp_guid, _ = gpt_image(img("wp.img"), [(ESP_TYPE, esp_sectors, esp), (C3OS_TYPE, 256 * 2048, None)], 330)
    wp = ["-fw_cfg", "name=opt/c3os/boot-disk-guid,string=" + wp_guid.bytes_le.hex()]
    q = Qemu("wp-first", [*wp, *usb_disk("stick", img("wp.img"), "1")])    # formatted and set up while writable
    q.login()
    rc, _ = q.cmd("echo written-before > /root/wp.txt && sync")
    q.send("poweroff"); q.wait_exit(60); q.quit()
    before = (sha(img("wp.img")), sha(img("foreign.img")))
    q = Qemu("wp-stick", [*wp, *usb_disk("stick", img("wp.img"), "1", readonly=True),
                          *usb_disk("foreign", img("foreign.img"), "2", readonly=True)])
    q.login()
    boot = q.buf
    rc1, listed = q.cmd("lsdisk") if AMD64 else (0, "")  # the PC port lists the disks; its flag is what Files reads
    disks = [l for l in lines(listed, "USB") if l.startswith("disk")]
    case("wp-listed", "write-protected USB disks are reported as write protected",
         rc == 0 and rc1 == 0 and (not AMD64 or len(disks) == 2 and all("write protected" in l for l in disks))
         and len(re.findall(r"\[usb\] port .*, write protected", boot)) == 2, lines(boot, "write protected") + disks)
    start = len(q.buf)
    rc1, text = q.cmd("cat /root/wp.txt")
    rc2, refused = q.cmd("echo new > /root/wp-new.txt")
    q.cmd("sync")
    time.sleep(5)                                       # nothing may keep retrying a write and saying so
    noise = [l for l in lines(q.buf[start:], "[usb]", "[blk]", "[fs]", "I/O") if "wp-new" not in l]
    q.send("poweroff")
    off = q.wait_exit(60)
    q.quit()
    case("wp-root", "the system starts from a write-protected stick, reads it, refuses a write, stays quiet and powers off",
         rc1 == 0 and "written-before" in text and rc2 not in (0, None) and not noise and off
         and "the boot disk is write protected" in boot and "kernel log goes to" not in boot
         and "the volume is mounted read-only" in boot, lines(boot, "[fs]", "write protected") + lines(refused, "wp-new") + noise[:8])
    case("wp-intact", "not one byte of the write-protected images has changed",
         (sha(img("wp.img")), sha(img("foreign.img"))) == before, [])

    layout_cases()
    pull_cases()
    summary()

def summary():
    failed = [r for r in results if not r[2]]
    log("\n== %d cases, %d failed; console logs and images: %s" % (len(results), len(failed), OUT))
    sys.exit(1 if failed else 0)

if __name__ == "__main__":
    main()
