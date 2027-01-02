#!/usr/bin/env python3
"""Boot the PC stick image as a PC would, and check what it does (docs/platforms/pc-boot.md).

    tools/pc-boot-test.py [build dir]          (default: build-amd64; needs `make SOC=qemu-pc pc-image` first)

The stick is built from the extent file alone (senos-pc.ext, what the writing tool puts on the real one), over
stale 0xff bytes wherever a zero has to arrive. QEMU q35 with OVMF starts it from a USB stick on an xHCI controller; a USB keyboard sits
two hubs deep; the screen is the firmware's framebuffer; there is no virtio device and nothing is told to the
guest on the command line. Two dummy internal disks (NVMe and SATA) are attached and must not change by one
byte. Checked:

  console    the desktop comes without a key; after Esc during the boot it shows the kernel log and waits
  usb        the system knows the boot stick by the GUID the firmware reported, runs from its MeoOS partition
             and writes SENOS/KERNEL.LOG
  keyboard   a key press on the USB keyboard brings up the desktop
  persist    a file written in the first boot is there in the second
  power      "reboot" starts the machine again, "poweroff" switches it off through ACPI alone; with ACPI mode
             switched off (through the QEMU monitor) it stays on and says that it is safe to turn it off
  nopit      the same image starts on a machine without a PIT
  internal   the dummy disks are byte-identical afterwards, and the boot log lists them from a task started after
             root was mounted. A SATA disk that stays silent cannot be tested this way: QEMU gives no conclusive
             answer for it

Screenshots and logs go to <build>/pc-boot-test/. OVMF_CODE and OVMF_VARS in the environment name the
firmware files. The serial port of the emulated machine is used to drive the shell; a real PC has none."""
import hashlib, json, os, re, select, shutil, socket, struct, subprocess, sys, tempfile, time

BUILD = sys.argv[1] if len(sys.argv) > 1 else "build-amd64"
OUT = os.path.join(BUILD, "pc-boot-test")
SECTOR = 512
SSH_KEY = os.environ.get("SSH_KEY")     # the private key that belongs to the image's: then SSH is checked too
SSH_PORT = int(os.environ.get("SSH_PORT", "52650"))     # another when two runs share a computer
FIRMWARE = [("/usr/share/OVMF/OVMF_CODE_4M.fd", "/usr/share/OVMF/OVMF_VARS_4M.fd"),
            ("/usr/share/OVMF/OVMF_CODE.fd", "/usr/share/OVMF/OVMF_VARS.fd"),
            ("/opt/homebrew/share/qemu/edk2-x86_64-code.fd", "/opt/homebrew/share/qemu/edk2-i386-vars.fd")]
failures = []


def version():
    """The version the tree builds: the Makefile's VERSION, or VERSION in the environment as make takes it."""
    with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "Makefile")) as f:
        return os.environ.get("VERSION") or re.search(r"^VERSION \?= *(\S+)", f.read(), re.M).group(1)


def check(ok, what):
    print(("PASS " if ok else "FAIL ") + what, flush=True)
    if not ok:
        failures.append(what)


def cores_online(text, what):
    """Every core of the machine (QEMU_SMP, at most the 32 the kernel uses) has reported in this boot's log."""
    want = min(int(os.environ.get("QEMU_SMP", "4")), 32)
    seen = set(re.findall(r"\[smp\] cpu (\d+) online", text))
    check(len(seen) + 1 == want, f"smp: {what} runs on {len(seen) + 1} of {want} cores")


def all_ram_counted(m):
    """The boot log names about all of the machine's RAM (QEMU_MEM, whole GB), and programs can use it."""
    gb = int(os.environ.get("QEMU_MEM", "8G").rstrip("G"))
    usable = re.findall(r"\[mem\] (\d+) MB usable", m.log.decode("latin1"))
    mb = int(usable[-1]) if usable else 0
    check(gb * 1024 - 400 <= mb <= gb * 1024, f"ram: {mb} MB of {gb} GB are counted")
    m.line("cat /proc/meminfo; echo mem-$((40+2))")
    m.expect("mem-42", 60)
    log = m.log.decode("latin1")
    pool = re.findall(r"PagesTotal:\s+(\d+) kB", log)
    pool_mb = int(pool[-1]) // 1024 if pool else 0
    check(pool_mb >= mb - 300, f"ram: programs can use {pool_mb} MB of them")
    check("left out" not in log, "ram: none is left out")


def guest_sum(m, path):
    at = m.pos
    m.line(f"sha256sum {path}; echo sum-$((40+2))")
    if not m.expect("sum-42", 1800):
        return ""
    found = re.findall(rb"([0-9a-f]{64})\s+" + re.escape(path.encode()), m.log[at:m.pos])
    return found[-1].decode() if found else ""


def msi_lines(m):
    """{line name: messages arrived} of the msi-N rows of /proc/interrupts."""
    at = m.pos
    m.line("cat /proc/interrupts; echo irq-$((40+2))")
    if not m.expect("irq-42", 60):
        return {}
    rows = (line.split() for line in m.log[at:m.pos].decode("latin1").splitlines())
    return {f[-1]: sum(int(n) for n in f[1:-1]) for f in rows if f and f[-1].startswith("msi-")}


def scp_to(local, remote, upload=True):
    return subprocess.run(["scp", "-O", "-q", "-P", str(SSH_PORT), "-i", SSH_KEY, "-o", "IdentitiesOnly=yes",
                           "-o", "BatchMode=yes", "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null",
                           local, "root@127.0.0.1:" + remote if upload else remote], capture_output=True, text=True, timeout=1800).returncode == 0


def scp_from(remote, local):
    return scp_to("root@127.0.0.1:" + remote, local, upload=False)


def check_rate(rate, what):
    """A transfer far below this means received frames wait for a slow poll (docs/drivers/e1000e.md)."""
    floor = float(os.environ.get("SCP_MIN_MBS", "1"))
    check(rate >= floor, f"network: {what} runs at {rate:.1f} MB/s (at least {floor:g})")


def firmware():
    code, store = os.environ.get("OVMF_CODE"), os.environ.get("OVMF_VARS")
    if not code:
        code, store = next(((c, v) for c, v in FIRMWARE if os.path.exists(c) and os.path.exists(v)), (None, None))
    if not code:
        sys.exit("no OVMF firmware found: set OVMF_CODE and OVMF_VARS")
    return code, store


class Machine:
    def __init__(self, name, stick, disks, machine="q35"):
        nic = ["-nic", "none"]
        if SSH_KEY:                                     # the wired card, reachable from this computer only
            nic = ["-netdev", f"user,id=n1,hostfwd=tcp:127.0.0.1:{SSH_PORT}-:22", "-device", "e1000e,netdev=n1"]
        code, store = firmware()
        variables, qmp = os.path.join(OUT, name + ".vars"), os.path.join(OUT, "qmp.sock")
        shutil.copy(store, variables)           # a variable store of its own: OVMF then writes no disk
        if os.path.exists(qmp):
            os.unlink(qmp)
        args = ["qemu-system-x86_64", "-M", machine, "-cpu", "max", "-smp", os.environ.get("QEMU_SMP", "4"), "-m", os.environ.get("QEMU_MEM", "8G"),
                "-drive", f"if=pflash,format=raw,readonly=on,file={code}",
                "-drive", f"if=pflash,format=raw,file={variables}",
                "-vga", "std", *nic, "-display", "none", "-serial", "stdio",
                "-qmp", f"unix:{qmp},server=on,wait=off",
                "-device", "nec-usb-xhci,id=xhci",            # offers MSI, as a PC's controller does
                "-device", "usb-hub,bus=xhci.0,port=1",
                "-device", "usb-hub,bus=xhci.0,port=1.1",
                "-device", "usb-kbd,bus=xhci.0,port=1.1.1",
                "-drive", f"if=none,id=stick,format=raw,file={stick}",
                # on a root port: OVMF's boot order does not find a stick behind hubs, and would start its shell
                "-device", "usb-storage,bus=xhci.0,port=2,drive=stick,bootindex=0",
                "-drive", f"if=none,id=nvme,format=raw,file={disks[0]}", "-device", "nvme,drive=nvme,serial=dummy0",
                "-drive", f"if=none,id=sata,format=raw,file={disks[1]}", "-device", "ide-hd,drive=sata"]
        self.name, self.log, self.pos = name, b"", 0
        self.q = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        for _ in range(100):
            if os.path.exists(qmp):
                break
            time.sleep(0.1)
        self.sock = socket.socket(socket.AF_UNIX)
        self.sock.connect(qmp)
        self.qmp_file = self.sock.makefile("rw")
        self.qmp_file.readline()
        self.qmp("qmp_capabilities")

    def qmp(self, command, **args):
        self.qmp_file.write(json.dumps({"execute": command, "arguments": args}) + "\n")
        self.qmp_file.flush()
        while True:
            reply = self.qmp_file.readline()
            if not reply or '"return"' in reply or '"error"' in reply:
                return reply

    def expect(self, text, timeout=240):
        """Wait for text on the console after what the last call matched."""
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

    def screenshot(self, what):
        self.qmp("screendump", filename=os.path.join(OUT, f"{self.name}-{what}.ppm"))

    def close(self):
        """Power off from the shell, so that the log and the file system are written out. True: the machine
        switched itself off."""
        self.line("poweroff")
        off = True
        try:
            self.q.wait(60)
        except subprocess.TimeoutExpired:
            off = False
            self.kill()
        self.log += self.q.stdout.read() or b""
        with open(os.path.join(OUT, self.name + ".console"), "wb") as f:
            f.write(self.log)
        return off

    def kill(self):
        self.q.kill()
        self.q.wait()


def build_stick(extents, path):
    """What the writing tool does on the real stick (docs/system/stick-layout.md), into a sparse file."""
    with open(extents, "rb") as src, open(path, "wb") as dst:
        magic, version, count, total = struct.unpack("<8sIIQ", src.read(24))
        if magic != b"SENOSEXT" or version != 1:
            sys.exit(extents + ": not an extent file")
        table = [struct.unpack("<QQ", src.read(16)) for _ in range(count)]
        dst.truncate(total * SECTOR)
        data_first = next(first for first, _ in table if first >= 8 * 1024 * 2048)     # past the system partition
        for first, sectors in ((0, 64 * 2048), (data_first, 12 * 8), (total - 64, 64)):
            dst.seek(first * SECTOR)
            dst.write(b"\xff" * (sectors * SECTOR))
        for first, sectors in table:
            dst.seek(first * SECTOR)
            dst.write(src.read(sectors * SECTOR))


def digest(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def ssh(command, *options, key=True):
    base = ["ssh", "-p", str(SSH_PORT), "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null",
            "-o", "BatchMode=yes", "-o", "ConnectTimeout=20", "-o", "IdentitiesOnly=yes"]
    base += ["-i", SSH_KEY] if key else ["-o", "PreferredAuthentications=password", "-o", "PubkeyAuthentication=no"]
    try:
        return subprocess.run(base + [*options, "root@127.0.0.1", command], capture_output=True, text=True, timeout=90)
    except subprocess.TimeoutExpired:
        return subprocess.CompletedProcess(base, 255, "", "timed out")


def host_key():
    """The server's ed25519 public key, as ssh itself accepts and records it (the server refuses ssh-keyscan, which
    lacks strict key exchange); "" if there is no connection."""
    with tempfile.NamedTemporaryFile(mode="r") as known:
        subprocess.run(["ssh", "-p", str(SSH_PORT), "-i", SSH_KEY, "-o", "IdentitiesOnly=yes", "-o", "BatchMode=yes",
                        "-o", "ConnectTimeout=20", "-o", "HostKeyAlgorithms=ssh-ed25519",
                        "-o", "StrictHostKeyChecking=accept-new", "-o", "UserKnownHostsFile=" + known.name,
                        "root@127.0.0.1", "true"], capture_output=True, timeout=90)
        fields = known.read().split()
    return " ".join(fields[1:3]) if len(fields) >= 3 else ""


def log_file(stick, name=b"KERNEL  LOG"):
    """The text of a file in SENOS on the image's first partition (FAT32 as tools/mkesp.py lays it out)."""
    with open(stick, "rb") as f:
        def sectors(lba, n=1):
            f.seek(lba * SECTOR)
            return f.read(n * SECTOR)
        entry = sectors(2)
        first = struct.unpack_from("<Q", entry, 32)[0]
        boot = sectors(first)
        spc, reserved, nfats = boot[13], struct.unpack_from("<H", boot, 14)[0], boot[16]
        fat_size, root = struct.unpack_from("<I", boot, 36)[0], struct.unpack_from("<I", boot, 44)[0]
        data = first + reserved + nfats * fat_size
        def find(cluster, name):
            d = sectors(data + (cluster - 2) * spc, spc)
            for at in range(0, len(d), 32):
                if d[at:at + 11] == name:
                    hi, lo = struct.unpack_from("<H", d, at + 20)[0], struct.unpack_from("<H", d, at + 26)[0]
                    return hi << 16 | lo, struct.unpack_from("<I", d, at + 28)[0]
            return 0, 0
        directory, _ = find(root, b"SENOS      ")
        start, size = find(directory, name)
        if not start:
            return ""
        return sectors(data + (start - 2) * spc, size // SECTOR).split(b"\0")[0].decode("latin1")


def main():
    extents = os.path.join(BUILD, "senos-pc.ext")
    if not os.path.exists(extents):
        sys.exit(f"{extents} is missing: make SOC=qemu-pc pc-image")
    os.makedirs(OUT, exist_ok=True)
    stick = os.path.join(OUT, "stick.img")
    build_stick(extents, stick)
    disks = [os.path.join(OUT, "nvme.img"), os.path.join(OUT, "sata.img")]
    for d in disks:
        with open(d, "wb") as f:
            f.write(os.urandom(32 << 20))
    before = [digest(d) for d in disks]

    m = Machine("first", stick, disks)
    check(m.login(), "boot through OVMF from the USB stick to a shell")
    time.sleep(8)
    check(b"press a key on the keyboard" not in m.log, "console: the desktop does not wait for a key")
    m.screenshot("desktop")
    first_key = ""
    if SSH_KEY:
        r = ssh("uname -a")
        check(r.returncode == 0 and "amd64" in r.stdout, f"ssh: log in with the key ({r.stderr.strip()[-120:]})")
        r = ssh("true", key=False)
        check(r.returncode != 0 and "publickey" in r.stderr and "password" not in r.stderr.split("(")[-1],
              "ssh: passwords are not offered")
        first_key = host_key()
        check(bool(first_key), "ssh: the server has a host key")
    all_ram_counted(m)
    if SSH_KEY:
        older, r = ssh("dmesg"), ssh("dmesg")          # each login writes a line: the newest one must be there
        logins = lambda t: t.count("logged in from")
        check(f"MeoOS {version()} on amd64" in r.stdout and logins(r.stdout) == logins(older.stdout) + 1,
              f"dmesg: the whole log since the start ({len(r.stdout)} bytes)")
    m.line("head -c 200000000 /dev/urandom > /root/big; sync; echo big-$((40+2))")
    check(m.expect("big-42", 1800), "data: a 200 MB file is written")
    big = guest_sum(m, "/root/big")
    msi_before = msi_lines(m)
    check(b"[e1000e] MSI interrupt" in m.log or not SSH_KEY, "network: the card interrupts by MSI")
    for mb in (10, 100) if SSH_KEY else ():
        data = os.urandom(mb * 1000 * 1000)
        path = os.path.join(OUT, "copy.bin")
        with open(path, "wb") as f:
            f.write(data)
        start = time.time()
        arrived = scp_to(path, "/root/copy.bin")
        rate = mb / (time.time() - start)
        check(arrived and guest_sum(m, "/root/copy.bin") == hashlib.sha256(data).hexdigest(),
              f"data: {mb} MB arrive over scp unchanged ({rate:.1f} MB/s)")
        check_rate(rate, f"an upload of {mb} MB")
        if mb == 10:                                        # the other direction
            start = time.time()
            returned = scp_from("/root/copy.bin", path + ".back")
            rate = mb / (time.time() - start)
            check(returned and digest(path + ".back") == hashlib.sha256(data).hexdigest(),
                  f"data: {mb} MB come back over scp unchanged")
            check_rate(rate, f"a download of {mb} MB")
            os.remove(path + ".back")
        os.remove(path)
        m.line("rm /root/copy.bin")
    if SSH_KEY:                                             # the card's line is the one that moved with the files
        rose = max((n - msi_before.get(name, 0) for name, n in msi_lines(m).items()), default=0)
        check(rose >= 1000, f"network: messages arrive while the files move ({rose} on the busiest msi line)")
        said = b"frames arrived without an interrupt: polling" in m.log
        print(f"     \"frames arrived without an interrupt: polling\" in the log: {'yes' if said else 'no'}")
    m.line("echo kept-$((40+2)) > /root/keep.txt; sync; dmesg")
    m.expect("# ", 60)
    time.sleep(3)
    m.line("reboot")
    check(m.login() and m.log.count(b"[acpi] reset register") >= 2, "power: reboot starts the machine again")
    check(big != "" and guest_sum(m, "/root/big") == big, "data: the 200 MB file reads back the same from the disk")
    m.line("rm /root/big; sync")
    time.sleep(3)
    check(m.close(), "power: poweroff switches the machine off through ACPI")
    log = m.log.decode("latin1")
    check("the system disk is the USB disk this system was started from" in log, "usb: runs from the stick's MeoOS partition")
    text = log_file(stick)
    check("started from GPT disk" in text and "loader: entered" in text,
          f"usb: SENOS/KERNEL.LOG holds the boot ({len(text)} bytes)")
    boots = log.split("[power] restarting")             # before "reboot" and after it
    cores_online(boots[0], "the first boot")
    cores_online(boots[-1], "the boot after \"reboot\"")
    check("EXCEPTION" not in log, "no fault in the first boot")
    mounted, listed = log.find("senfs mounted on /"), log.find("listing finished")
    check(0 <= mounted < listed, "internal: the disks are listed after root is mounted")
    usable = [int(l.split("[mem] ")[1].split()[0]) for l in log.splitlines() if "MB usable, " in l]
    check(bool(usable) and usable[0] > 7500, f"memory: the RAM of an 8 GB machine is used ({usable[:1]} MB)")

    m = Machine("second", stick, disks, machine="q35,pit=off")
    check(m.expect(": keyboard", 240), "keyboard: the USB keyboard is found")
    end = time.time() + 60
    while time.time() < end and not m.expect("press a key on the keyboard", 0.1):   # Esc while it boots
        m.qmp("send-key", keys=[{"type": "qcode", "data": "esc"}])
    check(b"press a key on the keyboard" in m.log, "console: after Esc the desktop waits for a key")
    time.sleep(1)
    m.screenshot("console")
    m.qmp("send-key", keys=[{"type": "qcode", "data": "spc"}])
    check(m.expect("a key was pressed", 30), "keyboard: a USB key press is seen")
    m.pos = 0
    check(m.login(), "nopit: starts without a PIT")
    m.line("cat /root/keep.txt")
    check(m.expect("kept-42", 30), "persist: the file of the first boot is there")
    if SSH_KEY:
        time.sleep(8)
        check(host_key() == first_key, "ssh: the same host key after a restart")
    m.close()
    check("EXCEPTION" not in m.log.decode("latin1"), "no fault in the second boot")
    steps = log_file(stick, b"BOOT    LOG")
    check("leaving the firmware" in steps, "logs: BOOT.LOG holds the steps of the UEFI stage")
    check("started from GPT disk" in log_file(stick, b"LAST    LOG"), "logs: LAST.LOG keeps the previous boot's log")
    check(log_file(stick, b"RAM     LOG") != "", "logs: RAM.LOG was written")

    m = Machine("acpi-off", stick, disks)
    check(m.login(), "boot for the power-off with ACPI mode off")
    time.sleep(3)
    m.qmp("human-monitor-command", **{"command-line": "o /h 0x604 0"})   # PM1a_CNT (16 bits): SCI_EN clear
    m.line("poweroff")
    said = m.expect("switching ACPI mode on", 90)
    try:
        m.q.wait(timeout=60)
    except subprocess.TimeoutExpired:
        pass
    check(said and m.q.poll() is not None, "power: with ACPI mode off it is switched on and the machine turns off")
    m.kill()
    with open(os.path.join(OUT, "acpi-off.console"), "wb") as f:
        f.write(m.log)

    check([digest(d) for d in disks] == before, "internal: the dummy NVMe and SATA disks are byte-identical")
    print(f"\n{len(failures)} failure(s); files in {OUT}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
