"""Move an A/B disk image to larger system slots: "tools/c3update.py migrate" (docs/system/updates.md).

The input is only read. The result is a new file: a new superblock, the boot state and both slots byte for byte,
and the data partition byte for byte at its new place and with its old size (the volume in it holds no disk
positions, so it can move; make disk-grow can enlarge it afterwards). It is written beside the output under a
temporary name, read back and compared, and only then given the output's name, which must not exist yet."""
import hashlib, os, stat, tempfile

import c3update
import c3version

CHUNK = 1 << 20

class Refused(Exception):
    """The disk cannot be moved; no output was written."""

def read_at(f, offset, size):
    f.seek(offset)
    data = f.read(size)
    if len(data) != size:
        raise Refused("unexpected end of %s" % f.name)
    return data

def region_sha(f, offset, size):
    digest = hashlib.sha256()
    for done in range(0, size, CHUNK):
        digest.update(read_at(f, offset + done, min(CHUNK, size - done)))
    return digest.digest()

def copy_region(src, src_offset, dst, dst_offset, size):
    """Copy a range into a new file; blocks of zeros are not written, so they stay holes."""
    zeros = bytes(c3update.BLOCK)
    for done in range(0, size, CHUNK):
        data = read_at(src, src_offset + done, min(CHUNK, size - done))
        if data.count(0) == len(data):
            continue
        for at in range(0, len(data), c3update.BLOCK):
            block = data[at:at + c3update.BLOCK]
            if block != zeros:
                dst.seek(dst_offset + done + at)
                dst.write(block)

def load_layout(src, path, file_size):
    """The superblock of the input, checked as ab_super_load() (lib/ab.c) checks it."""
    block = src.read(c3update.BLOCK)
    if c3update.is_old_super(block):
        raise Refused("%s has superblock format 1, which cannot be moved: build a new disk with "
                      "tools/c3update.py disk" % path)
    sb = c3update.parse_super(block)
    if not sb:
        if block.startswith(c3update.SUPER_MAGIC):
            raise Refused("the superblock of %s is damaged" % path)
        raise Refused("%s is not an A/B disk" % path)
    (a, b), slot, data_off, data_size = sb["slot_off"], sb["slot_size"], sb["data_off"], sb["data_size"]
    aligned = all(v % c3update.BLOCK == 0 for v in (a, b, slot, data_off, data_size))
    if (sb["flags"] or not aligned or not 2 * c3update.BLOCK <= slot <= c3update.SLOT_SIZE_MAX or data_size == 0
            or a < c3update.META_SIZE or b < a + slot or data_off < b + slot):
        raise Refused("the superblock of %s is inconsistent" % path)
    if data_off + data_size > file_size:
        raise Refused("%s is shorter than its superblock says (cut short?)" % path)
    return sb

def slot_version(f, offset, slot_size):
    """The version of the complete image in a slot (header and payload hash), or None. The signature is not
    checked: which key the disk's system trusts is not known here, and the loader checks it at every boot."""
    h = c3update.parse_image(read_at(f, offset, c3update.HDR_SIZE))
    if not h or h["payload_size"] > slot_size - c3update.HDR_SIZE:
        return None
    payload = read_at(f, offset + c3update.HDR_SIZE, h["payload_size"])
    return h["version"] if hashlib.sha256(payload).digest() == h["sha256"] else None

def publish(tmp, out):
    """Give the finished file its name without ever replacing another file."""
    try:
        os.link(tmp, out)           # fails if 'out' exists, in one step
    except FileExistsError:
        raise Refused("%s already exists" % out)
    except OSError:                 # a file system without hard links
        if os.path.lexists(out):
            raise Refused("%s already exists" % out)
        os.rename(tmp, out)
        return
    os.remove(tmp)

def migrate(path, out, slot_mb):
    """Write 'out' from the disk 'path' with slots of slot_mb MB. Returns a description of the result."""
    if os.path.lexists(out):
        raise Refused("%s already exists" % out)
    info = os.stat(path)
    if not stat.S_ISREG(info.st_mode):
        raise Refused("%s is not a disk image file" % path)
    slot_size = slot_mb << 20
    if slot_size > c3update.SLOT_SIZE_MAX:
        raise Refused("a slot must be smaller than 4 GB")
    with open(path, "rb") as src:
        old = load_layout(src, path, info.st_size)
        if slot_size <= old["slot_size"]:
            raise Refused("%s already has slots of %d MB" % (path, old["slot_size"] >> 20))
        versions = [slot_version(src, off, old["slot_size"]) for off in old["slot_off"]]
        if versions == [None, None]:
            raise Refused("neither slot of %s holds a complete system" % path)

        slot_off = (c3update.META_SIZE, c3update.META_SIZE + slot_size)
        data_off = c3update.META_SIZE + 2 * slot_size
        data_size = old["data_size"]
        # (source offset, destination offset, size): the boot state, the slots, the data partition
        regions = [(c3update.BLOCK, c3update.BLOCK, c3update.META_SIZE - c3update.BLOCK),
                   (old["slot_off"][0], slot_off[0], old["slot_size"]),
                   (old["slot_off"][1], slot_off[1], old["slot_size"]),
                   (old["data_off"], data_off, data_size)]

        fd, tmp = tempfile.mkstemp(prefix=os.path.basename(out) + ".", suffix=".tmp",
                                   dir=os.path.dirname(os.path.abspath(out)))
        try:
            with os.fdopen(fd, "w+b") as dst:
                os.chmod(tmp, stat.S_IMODE(info.st_mode))     # the volume holds accounts: no wider than before
                dst.truncate(data_off + data_size)
                dst.write(c3update.super_bytes(slot_off, slot_size, data_off, data_size))
                for src_offset, dst_offset, size in regions:
                    copy_region(src, src_offset, dst, dst_offset, size)
                dst.flush()
                os.fsync(dst.fileno())
                for src_offset, dst_offset, size in regions:
                    if region_sha(src, src_offset, size) != region_sha(dst, dst_offset, size):
                        raise Refused("the copy differs from %s: is a virtual machine writing to it?" % path)
                if [slot_version(dst, off, slot_size) for off in slot_off] != versions:
                    raise Refused("the slots of the copy do not verify")
            publish(tmp, out)
        finally:
            if os.path.lexists(tmp):
                os.remove(tmp)

    slots = ", ".join("slot %s = %s" % (n, "empty or incomplete" if v is None else "version %s" % c3version.text(v))
                      for n, v in zip("AB", versions))
    return ("%s: slots of %d MB (were %d MB), %s, data partition %d MB at 0x%x\n"
            "%s is unchanged. Start the new disk instead of it, e.g. make BUILD=<dir> AB_DISK=%s qemu-ab\n"
            "or move the old file aside and give the new one its name."
            % (out, slot_mb, old["slot_size"] >> 20, slots, data_size >> 20, data_off, path, out))
