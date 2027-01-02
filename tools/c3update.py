#!/usr/bin/env python3
"""Build, sign and inspect MeoOS system update images and A/B disks. Needs only Python 3.

    c3update.py keygen-test <key file>            create a TEST signing key (never for release)
    c3update.py pubkey <key file>                 print the public key (64 hex digits)
    c3update.py pubkey-header <pub hex | pub file> [--test] [--spare <pub hex | pub file>]...
                                                  print the C header that bakes the key into a build
    c3update.py image --key <key file> --version <X.Y.Z | n> [--name <text>] [--soc qemu-virt|qemu-pc]
          [--slot-mb 64] -o <out.upd> <c3os.bin>
                                                  wrap a system image in a signed update image; warns when it
                                                  fills 75% of a slot and fails when it does not fit one
    c3update.py disk -o <disk.img> [--size-mb 256] [--slot-mb 64] <system.upd>
                                                  create an A/B disk with the image in slot A. The file
                                                  is sparse, so a size over 4 GB (--size-mb 6144) costs
                                                  little room on the host.
    c3update.py migrate -o <new.img> [--slot-mb 64] <old.img>
                                                  copy an A/B disk to a new file with larger slots; boot state,
                                                  slots and data are kept, the old file is not changed
    c3update.py check-slots <disk.img>            say so if a disk's slots are smaller than new disks have
    c3update.py info <file.upd | disk.img>        show an image header, or a disk's boot state

A disk image written before superblock format 2 (magic C3OSDISK, 32-bit sizes) is refused by "info",
as it is by the loader and the kernel: build it again with "disk". "disk" always writes a new image.

Format and state machine: docs/system/updates.md and include/ab.h. The signature scheme is the one
of sdk/tools/c3sign.py (Ed25519 over purpose, zero byte, SHA-256) with the purpose "c3os-system".
Key files hold the 32-byte seed as hex, like c3sign.py key files."""
import hashlib, os, struct, sys, zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'sdk', 'tools'))   # the SDK's tools
import c3sign
import c3version

BLOCK = 4096
HDR_SIZE = 4096
IMG_MAGIC = b"C3OSUPD1"
PURPOSE = b"c3os-system"
# --soc: what an image is built for and where it is loaded (AB_IMG_TARGET and AB_LOAD_ADDR of soc/<soc>/ab_port.h)
TARGETS = {"qemu-virt": (b"qemu-virt-arm64", 0x40200000), "qemu-pc": (b"qemu-pc-amd64", 0x200000)}
# magic, format, header_size, version, flags, payload_size, load_addr, entry, target, name, sha256, key_id
HDR_FMT = "<8sIIIIIII16s32s32s8s"
SIGNED_LEN = struct.calcsize(HDR_FMT)
SUPER_MAGIC = b"C3OSDSK2"
SUPER_MAGIC_V1 = b"C3OSDISK"       # format 1: recognised only to refuse it
SUPER_FORMAT = 2
# magic, format, block, slot_off[2], slot_size, data_off, data_size, flags (+ crc): struct ab_super in
# include/ab.h, 64 bytes with the CRC. Positions and sizes are bytes in 64 bits, multiples of BLOCK.
SUPER_FMT = "<8sIIQQQQQI"
assert struct.calcsize(SUPER_FMT) == 60
SLOT_SIZE_MAX = 0xFFFFF000         # AB_SLOT_SIZE_MAX
STATE_MAGIC = 0x53424333
STATE_FMT = "<II8BIII"             # magic, seq, active, pending, tries, last_good, status[2], last_result, failed_slot, version[2], boot_count (+ crc)
META_SIZE = 0x100000
SLOT_MB = 64                       # size of each system slot of a new disk, MB
DISK_MB = 256                      # size of a new disk image unless --size-mb says otherwise, MB
OLD_SLOT_MB = 16                   # slots of disks made before SLOT_MB grew: still in use
SLOT_WARN_PERCENT = 75             # "image" warns when an image fills this much of a slot
TEST_MARK = "TEST ONLY - NOT FOR RELEASE"

def die(msg):
    sys.exit("c3update: " + msg)

def load_seed(path):
    try:
        lines = [l for l in open(path).read().split("\n") if l and not l.startswith("#")]
        seed = bytes.fromhex(lines[0].strip())
    except (OSError, ValueError, IndexError):
        die("cannot read a signing key from %s" % path)
    if len(seed) != 32:
        die("%s is not a MeoOS signing key" % path)
    return seed

def build_image(seed, payload, version, name, soc="qemu-virt"):
    target, load = TARGETS[soc]
    pub = c3sign.public_key(seed)
    if len(name.encode()) > 31:
        die("the image name is longer than 31 bytes: " + name)    # a cut name would lose the build number
    head = struct.pack(HDR_FMT, IMG_MAGIC, 1, HDR_SIZE, version, 0, len(payload), load, load,
                       target, name.encode()[:31], hashlib.sha256(payload).digest(),
                       hashlib.sha256(pub).digest()[:8])
    sig = c3sign.sign(seed, PURPOSE + b"\0" + hashlib.sha256(head).digest())
    return (head + sig).ljust(HDR_SIZE, b"\0") + payload

def check_image_size(size, slot_mb):
    """Stop when an update image of 'size' bytes (header included) does not fit a slot; warn when it nearly
    fills one or no longer fits the slots of older disks."""
    slot_size = slot_mb << 20
    if size > slot_size:
        die("the image is %d bytes, a %d MB slot holds %d: it does not fit" % (size, slot_mb, slot_size))
    if size * 100 >= slot_size * SLOT_WARN_PERCENT:
        print("c3update: WARNING: the image fills %d%% of a %d MB slot (%d of %d bytes)"
              % (size * 100 // slot_size, slot_mb, size, slot_size), file=sys.stderr)
    if size > OLD_SLOT_MB << 20 and slot_mb > OLD_SLOT_MB:
        print("c3update: note: the image does not fit disks with %d MB slots; move those with 'c3update.py migrate'"
              % OLD_SLOT_MB, file=sys.stderr)

def parse_image(data):
    if len(data) < HDR_SIZE or data[:8] != IMG_MAGIC:
        return None
    f = struct.unpack(HDR_FMT, data[:SIGNED_LEN])
    keys = ("magic", "format", "header_size", "version", "flags", "payload_size", "load_addr", "entry",
            "target", "name", "sha256", "key_id")
    h = dict(zip(keys, f))
    h["signature"] = data[SIGNED_LEN:SIGNED_LEN + 64]
    return h

def state_bytes(seq, active, pending, tries, last_good, status, last_result, failed, versions, boots):
    body = struct.pack(STATE_FMT, STATE_MAGIC, seq, active, pending, tries, last_good, status[0], status[1],
                       last_result, failed, versions[0], versions[1], boots)
    return body + struct.pack("<I", zlib.crc32(body))

def parse_state(block):
    n = struct.calcsize(STATE_FMT)
    f = struct.unpack(STATE_FMT, block[:n])
    crc, = struct.unpack("<I", block[n:n + 4])
    if f[0] != STATE_MAGIC or crc != zlib.crc32(block[:n]):
        return None
    return dict(seq=f[1], active=f[2], pending=f[3], tries=f[4], last_good=f[5], status=f[6:8],
                last_result=f[8], failed=f[9], versions=f[10:12], boots=f[12])

def super_bytes(slot_off, slot_size, data_off, data_size):
    sb = struct.pack(SUPER_FMT, SUPER_MAGIC, SUPER_FORMAT, BLOCK, slot_off[0], slot_off[1], slot_size, data_off, data_size, 0)
    return sb + struct.pack("<I", zlib.crc32(sb))

def old_format_message(path):
    return ("%s has superblock format 1, format %d is needed: rebuild the disk image with tools/c3update.py disk"
            % (path, SUPER_FORMAT))

def parse_super(block):
    """The superblock as a dict; None if the block holds none or it is damaged. A format 1 superblock
    is reported by is_old_super(), not here."""
    n = struct.calcsize(SUPER_FMT)
    if len(block) < n + 4:
        return None
    f = struct.unpack(SUPER_FMT, block[:n])
    crc, = struct.unpack("<I", block[n:n + 4])
    if f[0] != SUPER_MAGIC or f[1] != SUPER_FORMAT or f[2] != BLOCK or crc != zlib.crc32(block[:n]):
        return None
    return dict(slot_off=f[3:5], slot_size=f[5], data_off=f[6], data_size=f[7], flags=f[8])

def is_old_super(block):
    return block[:8] == SUPER_MAGIC_V1

def slot_name(s):
    return {0: "A", 1: "B"}.get(s, "-")

def opt(args, name, default=None):
    if name in args:
        i = args.index(name); v = args[i + 1]; del args[i:i + 2]
        return v
    return default

def flag(args, name):
    if name in args:
        args.remove(name); return True
    return False

def main():
    args = sys.argv[1:]
    if len(args) == 2 and args[0] == "keygen-test":
        path = args[1]
        if os.path.exists(path):
            die("%s already exists" % path)
        os.makedirs(os.path.dirname(path) or ".", exist_ok=True)
        fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        with os.fdopen(fd, "w") as f:
            f.write("# MeoOS update signing key - %s. Generated for tests; do not ship devices that trust it.\n" % TEST_MARK)
            f.write(os.urandom(32).hex() + "\n")
        with open(path + ".pub", "w") as f:
            f.write("# MeoOS update public key - %s\n" % TEST_MARK)
            f.write(c3sign.public_key(load_seed(path)).hex() + "\n")
        print("TEST update signing key written to %s (%s)" % (path, TEST_MARK))
    elif len(args) == 2 and args[0] == "pubkey":
        print(c3sign.public_key(load_seed(args[1])).hex())
    elif len(args) >= 2 and args[0] == "pubkey-header":
        test = flag(args, "--test")
        spares = []
        while (spare := opt(args, "--spare")):
            spares.append(spare)

        def public(text):
            nonlocal test
            if os.path.exists(text):
                content = open(text).read()
                test = test or TEST_MARK in content
                text = [l for l in content.split("\n") if l and not l.startswith("#")][0]
            try:
                pub = bytes.fromhex(text.strip())
            except ValueError:
                pub = b""
            if len(pub) != 32:
                die("the public key must be 64 hex digits")
            return pub

        pub = public(args[1])
        spares = [public(s) for s in spares]
        print("/* Generated by tools/c3update.py: the key that system updates must be signed with.%s */"
              % (" " + TEST_MARK if test else ""))
        print("#define AB_PUBKEY_BYTES " + ", ".join("0x%02x" % b for b in pub))
        print("#define AB_PUBKEY_IS_TEST %d" % (1 if test else 0))
        if spares:
            print("#define AB_SPARE_PUBKEYS " + " ".join(
                "{ %s }," % ", ".join("0x%02x" % b for b in s) for s in spares))
    elif args and args[0] == "image":
        key, version, out = opt(args, "--key"), opt(args, "--version"), opt(args, "-o")
        name = opt(args, "--name")
        soc = opt(args, "--soc", "qemu-virt")
        if soc not in TARGETS:
            die("--soc is one of " + ", ".join(TARGETS))
        slot_mb = int(opt(args, "--slot-mb", str(SLOT_MB)))
        if not key or not version or not out or len(args) != 2:
            die("usage: image --key <key file> --version <X.Y.Z | n> [--name <text>] [--slot-mb 64] -o <out.upd> <c3os.bin>")
        try:
            number = c3version.parse(version)
        except ValueError as e:
            die(str(e))
        written = c3version.text(number)
        payload = open(args[1], "rb").read()
        if b"+disk-grant" in payload or b"+disk-erase" in payload:
            die("this kernel can write internal disks (DISK_INTERNAL_GRANT or DISK_INTERNAL_ERASE): it is never made into an update package")
        if b"COMPOSER_TEST_NOFLIP: a test kernel" in payload:
            die("this kernel starts the GPU desktop without page flips (COMPOSER_TEST_NOFLIP=1): it is never made into an update package")
        if b"COMPOSER_ROOT: a test image" in payload:
            die("this kernel lets a program on the disk compose (COMPOSER_ROOT=1): it is never made into an update package")
        check_image_size(HDR_SIZE + len(payload), slot_mb)
        image = build_image(load_seed(key), payload, number,
                            name or (("meoos-" if "." in written else "v") + written), soc)
        open(out, "wb").write(image)
        print("%s: version %s, %d bytes payload, sha256 %s" % (out, written, len(payload), hashlib.sha256(payload).hexdigest()[:16]))
    elif args and args[0] == "disk":
        out = opt(args, "-o")
        size_mb, slot_mb = int(opt(args, "--size-mb", str(DISK_MB))), int(opt(args, "--slot-mb", str(SLOT_MB)))
        if not out or len(args) != 2:
            die("usage: disk -o <disk.img> [--size-mb 256] [--slot-mb 64] <system.upd>")
        image = open(args[1], "rb").read()
        h = parse_image(image)
        slot_size = slot_mb << 20
        if not h or len(image) != HDR_SIZE + h["payload_size"]:
            die("%s is not a complete update image" % args[1])
        if slot_size > SLOT_SIZE_MAX:
            die("a slot must be smaller than 4 GB")
        if len(image) > slot_size:
            die("the image does not fit in a %d MB slot" % slot_mb)
        slot_off = (META_SIZE, META_SIZE + slot_size)
        data_off = META_SIZE + 2 * slot_size
        data_size = (size_mb << 20) - data_off      # Python integers: no 32-bit limit, the fields are 64 bits
        if data_size < 64 * BLOCK:
            die("the disk is too small for two slots and a data partition")
        sb = super_bytes(slot_off, slot_size, data_off, data_size)
        st = state_bytes(1, 0, 0xFF, 0, 0, (3, 0), 0, 0xFF, (h["version"], 0), 0)     # slot A good, B empty
        with open(out, "wb") as f:              # a new file: only the blocks written below take room (sparse)
            f.truncate(size_mb << 20)
            f.seek(0); f.write(sb)
            f.seek(0x1000); f.write(st)
            f.seek(slot_off[0]); f.write(image)
        print("%s: %d MB, slot A = version %s, slot B empty, data partition %d MB at 0x%x"
              % (out, size_mb, c3version.text(h["version"]), data_size >> 20, data_off))
    elif args and args[0] == "migrate":
        out = opt(args, "-o")
        slot_mb = int(opt(args, "--slot-mb", str(SLOT_MB)))
        if not out or len(args) != 2:
            die("usage: migrate -o <new.img> [--slot-mb 64] <old.img>")
        import c3migrate                        # it imports this file; only this command needs it
        try:
            print(c3migrate.migrate(args[1], out, slot_mb))
        except (c3migrate.Refused, OSError) as e:
            die(str(e))
    elif len(args) == 2 and args[0] == "check-slots":
        sb = parse_super(open(args[1], "rb").read(BLOCK))
        if sb and sb["slot_size"] < SLOT_MB << 20:
            print("c3update: NOTE: %s has %d MB system slots and was not rebuilt; new disks have %d MB.\n"
                  "          Keep its files with 'tools/c3update.py migrate -o <new.img> %s', or delete it."
                  % (args[1], sb["slot_size"] >> 20, SLOT_MB, args[1]))
    elif len(args) == 2 and args[0] == "info":
        data = open(args[1], "rb").read(BLOCK * 3)
        h = parse_image(data)
        if h:
            print("update image: version %s (%s), target %s, payload %d bytes, key id %s"
                  % (c3version.text(h["version"]), h["name"].rstrip(b"\0").decode(), h["target"].rstrip(b"\0").decode(),
                     h["payload_size"], h["key_id"].hex()))
            return
        if is_old_super(data[:BLOCK]):
            die(old_format_message(args[1]))
        sb = parse_super(data[:BLOCK])
        if not sb:
            die("%s is neither an update image nor an A/B disk" % args[1])
        print("disk: slot A at 0x%x, slot B at 0x%x, %d MB each, data at 0x%x (%d MB)"
              % (sb["slot_off"][0], sb["slot_off"][1], sb["slot_size"] >> 20, sb["data_off"], sb["data_size"] >> 20))
        copies = [parse_state(data[BLOCK * (1 + i):BLOCK * (2 + i)]) for i in range(2)]
        for i, c in enumerate(copies):
            if not c:
                print("state copy %d: INVALID" % i)
            else:
                print("state copy %d: seq %d active %s pending %s tries %d last_good %s status %s/%s versions %s/%s last_result %d"
                      % (i, c["seq"], slot_name(c["active"]), slot_name(c["pending"]), c["tries"],
                         slot_name(c["last_good"]), c["status"][0], c["status"][1], c3version.text(c["versions"][0]),
                         c3version.text(c["versions"][1]), c["last_result"]))
    else:
        sys.exit(__doc__)

if __name__ == "__main__":
    main()
