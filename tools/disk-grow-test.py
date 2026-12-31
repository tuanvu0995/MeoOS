#!/usr/bin/env python3
"""Tests of tools/disk-grow.py on made-up disks: it refuses whenever a system that could not read the grown volume
could boot the disk, and then changes nothing. Host only: python3 and the senfs tool.

    tools/disk-grow-test.py <senfs tool>"""
import hashlib, os, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import c3update

SENFS = os.path.abspath(sys.argv[1])
SLOT_B = c3update.META_SIZE + (c3update.SLOT_MB << 20)      # where "c3update.py disk" puts it
failed = 0

def image(version, new):
    body = (b"kernel " + (b"senfs-reads:grown" if new else b"from before growing")).ljust(65536, b"\0")
    return c3update.build_image(bytes(32), body, version, "test-%d" % version)

def digest(path):
    with open(path, "rb") as f:
        return hashlib.sha256(f.read()).hexdigest(), os.path.getsize(path)

def grow(disk, kernel="/nonexistent"):
    return subprocess.run([sys.executable, os.path.join(ROOT, "tools", "disk-grow.py"), "--senfs", SENFS,
                           "--kernel", kernel, disk, "512M"], capture_output=True, text=True)

def check(title, disk, grows, kernel="/nonexistent"):
    global failed
    before = digest(disk)
    r = grow(disk, kernel)
    if grows:
        ok = r.returncode == 0 and os.path.getsize(disk) == 512 << 20 and \
             subprocess.run([SENFS, "check", disk], capture_output=True).returncode == 0
    else:
        ok = r.returncode != 0 and "nothing was changed" in r.stderr and digest(disk) == before
    failed += not ok
    print("%s  %s" % ("PASS" if ok else "FAIL", title))
    if not ok:
        print(r.stdout + r.stderr)

with tempfile.TemporaryDirectory() as tmp:
    def ab(name, a, b):
        upd, disk = os.path.join(tmp, name + ".upd"), os.path.join(tmp, name + ".img")
        with open(upd, "wb") as f:
            f.write(a)
        subprocess.run([sys.executable, os.path.join(ROOT, "tools", "c3update.py"), "disk", "-o", disk, upd],
                       check=True, capture_output=True)
        subprocess.run([SENFS, "mkfs", disk], check=True, capture_output=True)
        if b:
            with open(disk, "r+b") as f:
                f.seek(SLOT_B)
                f.write(b)
        return disk

    check("old system in slot A, slot B empty: refused", ab("a", image(1, False), None), False)
    check("old system in slot A, new in B: refused", ab("b", image(1, False), image(2, True)), False)
    check("new system in slot A, old in B: refused", ab("c", image(2, True), image(1, False)), False)
    check("new system in both slots: grows", ab("d", image(1, True), image(2, True)), True)
    check("new system in slot A, slot B empty: grows", ab("e", image(1, True), None), True)
    check("slot B half written over an old system: it cannot boot, grows",
          ab("f", image(2, True), image(1, False)[:-100] + b"x" * 100), True)

    old, new = os.path.join(tmp, "old.elf"), os.path.join(tmp, "new.elf")
    for path, mark in ((old, b"nothing"), (new, b"senfs-reads:grown")):
        with open(path, "wb") as f:
            f.write(b"\x7fELF" + mark)
    plain = os.path.join(tmp, "plain.img")
    subprocess.run([SENFS, "mkfs", plain, "--create", "64M"], check=True, capture_output=True)
    check("plain disk, no kernel built: refused", plain, False)
    check("plain disk, old kernel: refused", plain, False, old)
    check("plain disk, current kernel: grows", plain, True, new)

sys.exit(1 if failed else 0)
