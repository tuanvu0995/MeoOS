#!/usr/bin/env python3
"""Tests of tools/c3update.py on made-up images and disks: the size check of "image" and "disk", and "migrate",
which must keep every byte it moves and never touch its input or an existing file. Host only: python3.

    tools/c3update-test.py

Exit status 0 only if every case passed."""
import hashlib, os, struct, subprocess, sys, tempfile, zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import c3update
import c3version

TOOL = os.path.join(ROOT, "tools", "c3update.py")
failed = 0

def tool(*args):
    return subprocess.run([sys.executable, TOOL] + list(args), capture_output=True, text=True)

def check(title, ok, r=None):
    global failed
    failed += not ok
    print("%s  %s" % ("PASS" if ok else "FAIL", title))
    if not ok and r:
        print(r.stdout + r.stderr)

def write(path, data, offset=None):
    with open(path, "wb" if offset is None else "r+b") as f:
        f.seek(offset or 0)
        f.write(data)
    return path

def read(path, offset=0, size=-1):
    with open(path, "rb") as f:
        f.seek(offset)
        return f.read(size)

def sha(path):
    return hashlib.sha256(read(path)).hexdigest()

def superblock(path):
    return c3update.parse_super(read(path, 0, c3update.BLOCK))

def size_cases(tmp):
    """With 1 MB slots, so that the files stay small: the limits are fractions of the slot."""
    key = os.path.join(tmp, "key")
    tool("keygen-test", key)
    for title, size, warns, fits in (("half a slot: silent", 512 << 10, False, True),
                                     ("75% of a slot: warns", 768 << 10, True, True),
                                     ("exactly a slot: warns", 1 << 20, True, True),
                                     ("one byte too large: fails, writes nothing", (1 << 20) + 1, False, False)):
        payload = write(os.path.join(tmp, "payload"), bytes(size - c3update.HDR_SIZE))
        out = os.path.join(tmp, "size.upd")
        if os.path.exists(out):
            os.remove(out)
        r = tool("image", "--key", key, "--version", "1", "--slot-mb", "1", "-o", out, payload)
        check("image of " + title,
              (r.returncode == 0) == fits and os.path.exists(out) == fits and ("WARNING" in r.stderr) == warns, r)

def version_cases(tmp):
    """X.Y.Z as a number: ordering against each other and against the plain numbers of older images."""
    n = c3version.number
    check("1.0.10 is newer than 1.0.9", n("1.0.10") > n("1.0.9"))
    check("parts order from the left", n("0.1.1023") < n("0.2.0") and n("0.1023.1023") < n("1.0.0"))
    check("plain 1, 2, 3 are older than 0.1.0", [c3version.parse(v) for v in "123"] == [1, 2, 3] and 3 < n("0.1.0"))
    check("written back as given; below 1024 as a plain number",
          all(c3version.text(n(v)) == v for v in ("0.1.0", "1.0.10", "1023.1023.1023"))
          and c3version.text(3) == "3" and c3version.text(1023) == "1023" and c3version.text(1024) == "0.1.0")
    for bad in ("0.0.0", "0", "1024.0.0", "1.1024.0", "1.0.1024", "1.0", "1.0.0.0", "v1.0.0", "1.0.-1", "4294967296"):
        try:
            c3version.parse(bad)
            check("version %r is refused" % bad, False)
        except ValueError:
            check("version %r is refused" % bad, True)

    key = os.path.join(tmp, "vkey")
    tool("keygen-test", key)
    payload = write(os.path.join(tmp, "vpayload"), bytes(1000))
    out = os.path.join(tmp, "v.upd")
    r = tool("image", "--key", key, "--version", "1.0.10", "-o", out, payload)
    h = c3update.parse_image(read(out)) if r.returncode == 0 else None
    check("image --version 1.0.10: number in the header, name meoos-1.0.10",
          h is not None and h["version"] == n("1.0.10") and h["name"].rstrip(b"\0") == b"meoos-1.0.10", r)
    check("info writes it as X.Y.Z", "version 1.0.10 (meoos-1.0.10)" in tool("info", out).stdout)
    r = tool("image", "--key", key, "--version", "7", "-o", out, payload)
    check("image --version 7: a plain number as before",
          r.returncode == 0 and c3update.parse_image(read(out))["version"] == 7 and "version 7 (v7)" in tool("info", out).stdout, r)
    os.remove(out)
    r = tool("image", "--key", key, "--version", "0.0.0", "-o", out, payload)
    check("image --version 0.0.0: refused, writes nothing", r.returncode != 0 and not os.path.exists(out), r)

def image(version, size):
    """A complete update image of 'size' payload bytes; the signature does not matter to the host tools."""
    return c3update.build_image(bytes(32), os.urandom(size), version, "test-%d" % version)

def old_disk(tmp, name, slot_mb=16, size_mb=128):
    """A disk as a system has used it: two versions, a trial under way, files on the data partition."""
    disk = os.path.join(tmp, name)
    upd = write(os.path.join(tmp, "v1.upd"), image(1, 200000))
    r = tool("disk", "-o", disk, "--slot-mb", str(slot_mb), "--size-mb", str(size_mb), upd)
    if r.returncode:
        sys.exit("c3update-test: cannot make a disk: " + r.stderr)
    sb = superblock(disk)
    write(disk, image(2, 300000), sb["slot_off"][1])
    for copy, seq in ((0, 41), (1, 42)):
        state = c3update.state_bytes(seq, 0, 1, 2, 0, (3, 2), 0, 0xFF, (1, 2), 7)
        write(disk, state.ljust(c3update.BLOCK, b"\0"), c3update.BLOCK * (1 + copy))
    write(disk, os.urandom(70000), sb["data_off"])
    write(disk, os.urandom(c3update.BLOCK), sb["data_off"] + sb["data_size"] - c3update.BLOCK)
    return disk

def migrate_cases(tmp):
    old = old_disk(tmp, "old.img")
    before, was = sha(old), superblock(old)
    new = os.path.join(tmp, "new.img")
    r = tool("migrate", "-o", new, old)
    check("migrate succeeds", r.returncode == 0, r)
    if r.returncode:
        return
    now = superblock(new)
    check("input unchanged", sha(old) == before)
    check("new slots have 64 MB, the data partition keeps its size",
          now["slot_size"] == 64 << 20 and now["data_size"] == was["data_size"]
          and now["data_off"] == c3update.META_SIZE + (128 << 20)
          and os.path.getsize(new) == now["data_off"] + now["data_size"])
    check("boot state byte for byte (trial, tries, sequence)",
          read(new, c3update.BLOCK, 2 * c3update.BLOCK) == read(old, c3update.BLOCK, 2 * c3update.BLOCK))
    check("both slots byte for byte",
          all(read(new, now["slot_off"][s], was["slot_size"]) == read(old, was["slot_off"][s], was["slot_size"])
              for s in (0, 1)))
    check("data partition has the same SHA-256",
          hashlib.sha256(read(new, now["data_off"], now["data_size"])).digest()
          == hashlib.sha256(read(old, was["data_off"], was["data_size"])).digest())
    check("the new file is sparse", os.stat(new).st_blocks * 512 < 16 << 20)
    check("info reads the new disk", "64 MB each" in tool("info", new).stdout)

    made = sha(new)
    r = tool("migrate", "-o", new, old)
    check("existing output: refused and left as it is", r.returncode != 0 and "already exists" in r.stderr
          and sha(new) == made, r)
    r = tool("migrate", "-o", old, old)
    check("output equal to input: refused", r.returncode != 0 and sha(old) == before, r)

def refused(tmp, title, disk, words, *args):
    out = os.path.join(tmp, "refused.img")
    before = sha(disk)
    r = tool("migrate", "-o", out, *args, disk)
    check(title + ": refused, nothing written",
          r.returncode != 0 and words in r.stderr and not os.path.exists(out) and sha(disk) == before
          and not [n for n in os.listdir(tmp) if n.endswith(".tmp")], r)

def refusal_cases(tmp):
    small = old_disk(tmp, "small.img", slot_mb=1, size_mb=4)
    good = read(small)
    def variant(name, data, offset):
        path = write(os.path.join(tmp, name), good)
        return write(path, data, offset)

    refused(tmp, "damaged superblock", variant("bad.img", bytes([good[40] ^ 0x10]), 40), "damaged",
            "--slot-mb", "2")
    body = c3update.super_bytes((c3update.META_SIZE, c3update.META_SIZE), 1 << 20, 3 << 20, 1 << 20)
    refused(tmp, "overlapping slots with a right CRC", variant("overlap.img", body, 0), "inconsistent",
            "--slot-mb", "2")
    v1 = struct.pack("<8sIIIIII", c3update.SUPER_MAGIC_V1, 1, 0x100000, 0x200000, 1 << 20, 0x300000, 1 << 20)
    refused(tmp, "format 1", variant("v1.img", v1 + struct.pack("<I", zlib.crc32(v1)), 0), "format 1",
            "--slot-mb", "2")
    refused(tmp, "plain disk", variant("plain.img", bytes(c3update.BLOCK), 0), "not an A/B disk", "--slot-mb", "2")
    cut = write(os.path.join(tmp, "cut.img"), good[:-c3update.BLOCK])
    refused(tmp, "image cut short", cut, "shorter", "--slot-mb", "2")
    refused(tmp, "slots not larger", small, "already has slots", "--slot-mb", "1")
    empty = write(os.path.join(tmp, "empty.img"), good)
    for off in superblock(small)["slot_off"]:
        write(empty, bytes(c3update.HDR_SIZE), off)
    refused(tmp, "no complete system in either slot", empty, "neither slot", "--slot-mb", "2")

    r = tool("check-slots", small)
    check("check-slots names a disk with small slots", r.returncode == 0 and "was not rebuilt" in r.stdout, r)

with tempfile.TemporaryDirectory() as tmp:
    version_cases(tmp)
    size_cases(tmp)
    migrate_cases(tmp)
    refusal_cases(tmp)

print("== %s" % ("all cases passed" if not failed else "%d case(s) FAILED" % failed))
sys.exit(1 if failed else 0)
