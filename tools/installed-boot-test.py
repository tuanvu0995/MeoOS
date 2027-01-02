#!/usr/bin/env python3
"""Does UEFI firmware start a disk that lib/installwrite.c made? (docs/system/installer-design.md)

    tools/installed-boot-test.py [build dir]
        (default: build-amd64; needs `make SOC=qemu-pc BUILD=<dir> <dir>/c3os.bin <dir>/system.upd` first)

tests/host/installwrite_test writes the disk, with the build's signed system.upd, into a sparse file; QEMU q35
with OVMF starts from it as its only NVMe disk, so the loader on the system partition starts the image of slot A. Then a byte
of slot A is changed and it is started again: the loader says so in BOOT.LOG and boots itself. Its data volume is left empty: the system is not expected to find a root
there yet. OVMF_CODE and OVMF_VARS name the firmware files (a Linux distribution's are found without them). Exit
status 1 if a check fails."""
import os, select, shutil, struct, subprocess, sys, tempfile, time, uuid

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
BUILD = sys.argv[1] if len(sys.argv) > 1 else "build-amd64"
failures = []


FIRMWARE = [("/usr/share/OVMF/OVMF_CODE_4M.fd", "/usr/share/OVMF/OVMF_VARS_4M.fd"),
            ("/usr/share/OVMF/OVMF_CODE.fd", "/usr/share/OVMF/OVMF_VARS.fd")]


def check(ok, what):
    print(("PASS " if ok else "FAIL ") + what, flush=True)
    if not ok:
        failures.append(what)


def start(code, store, variables, image):
    """One boot of the disk; the serial console's text."""
    shutil.copy(store, variables)
    q = subprocess.Popen(["qemu-system-x86_64", "-M", "q35", "-cpu", "max", "-smp", "4", "-m", "2G",
                          "-drive", f"if=pflash,format=raw,readonly=on,file={code}",
                          "-drive", f"if=pflash,format=raw,file={variables}",
                          "-vga", "std", "-nic", "none", "-display", "none", "-serial", "stdio",
                          "-drive", f"if=none,id=d0,format=raw,file={image}",
                          "-device", "nvme,drive=d0,serial=INSTALLED0001"],
                         stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    log, end = b"", time.time() + 240
    try:
        while b"listing finished" not in log and time.time() < end and q.poll() is None:
            if select.select([q.stdout], [], [], 0.5)[0]:
                log += os.read(q.stdout.fileno(), 65536)
        time.sleep(2)
    finally:
        q.kill()
        q.wait()
    return log.decode("latin1")


def stage_said(image, words):
    """The UEFI stage's lines are in BOOT.LOG on the system partition, the first 65 MiB of the disk."""
    with open(image, "rb") as f:
        return words in f.read(65 << 20)


def damage_slot_a(image):
    with open(image, "r+b") as f:
        f.seek(2 * 512)
        entries = f.read(128 * 128)
        slot = uuid.UUID("955f9242-57d5-4229-bd7c-461dcb72a1fb").bytes_le
        first = next(struct.unpack_from("<Q", entries, at + 32)[0] for at in range(0, len(entries), 128)
                     if entries[at:at + 16] == slot)
        f.seek(first * 512 + 4096 + 100000)
        byte = f.read(1)
        f.seek(-1, 1)
        f.write(bytes([byte[0] ^ 1]))


def main():
    code, store = os.environ.get("OVMF_CODE"), os.environ.get("OVMF_VARS")
    if not code or not store:
        code, store = next((p for p in FIRMWARE if all(map(os.path.exists, p))), (None, None))
    if not code:
        sys.exit("no OVMF firmware found: set OVMF_CODE and OVMF_VARS")
    out = os.path.join(BUILD, "installed-test")
    os.makedirs(out, exist_ok=True)
    host = tempfile.mkdtemp()
    image, variables = os.path.join(out, "disk.img"), os.path.join(out, "vars.fd")
    test = os.path.join(host, "installwrite_test")
    subprocess.run(["make", "-s", "-C", os.path.join(ROOT, "tests/host"), "OUT=" + host, test], check=True)
    r = subprocess.run([test, os.path.join(BUILD, "system.upd"), image], capture_output=True, text=True)
    check(r.returncode == 0, "the disk is written and reads back")
    shutil.rmtree(host)
    text = start(code, store, variables, image)
    check("on amd64/PC" in text, "the firmware starts the kernel from the disk")
    check("started from GPT disk 00000001-0000-0000-0000-000000000000" in text, "the loader names this disk")
    check("part 1: EFI system, 67M, FAT" in text and "part 6: " in text, "the kernel lists the six partitions")
    check(stage_said(image, b"this is the image of system slot A"), "the loader started the image of slot A")
    damage_slot_a(image)
    text = start(code, store, variables, image)
    check(stage_said(image, b"slot A does not have its hash"), "a damaged slot A is noticed")
    check("on amd64/PC" in text and "listing finished" in text, "and the loader boots itself")
    if failures:
        print(text[-3000:])
    os.remove(image)
    os.remove(variables)
    sys.exit(1 if failures else 0)


main()
