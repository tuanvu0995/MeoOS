"""A FAT32 disk image as another system would make it for a USB stick: an MBR with one partition, long names.
Only what the tests of lib/fatread.c's user need; no mkfs or mtools on the build machine."""
import struct

SECTOR = 512
FIRST = 2048                                # where the partition starts
RESERVED = 32
END = 0x0FFFFFFF
DATE, TIME = 46 << 9 | 12 << 5 | 31, 13 << 11 | 30 << 5     # 2026-12-31 13:30


def image(path, label, tree, size_mb=64):
    """tree: {name: bytes (a file) or dict (a folder)}"""
    total = size_mb * 1024 * 1024 // SECTOR - FIRST
    fat_sectors = (total * 4 + SECTOR - 1) // SECTOR
    data = RESERVED + 2 * fat_sectors
    fat = [0x0FFFFFF8, END]
    clusters = {}

    def store(content):
        """The first cluster of a new chain that holds content."""
        n = max(1, (len(content) + SECTOR - 1) // SECTOR)
        first = len(fat)
        for i in range(n):
            clusters[first + i] = content[i * SECTOR:(i + 1) * SECTOR].ljust(SECTOR, b"\0")
            fat.append(first + i + 1 if i + 1 < n else END)
        return first

    def entry(short, attr, cluster, size):
        return struct.pack("<11sB8xHHHHI", short, attr, cluster >> 16, TIME, DATE, cluster & 0xFFFF, size)

    def long_entries(name, short):
        units = name.encode("utf-16-le")
        units = [units[i:i + 2] for i in range(0, len(units), 2)]
        checksum = 0
        for c in short:
            checksum = ((checksum >> 1 | checksum << 7) + c) & 255
        count = (len(units) + 12) // 13
        out = b""
        for part in range(count, 0, -1):
            piece = units[(part - 1) * 13:part * 13]
            if len(piece) < 13:
                piece = piece + [b"\0\0"] + [b"\xff\xff"] * (12 - len(piece))
            raw = b"".join(piece)
            out += struct.pack("<B10sBBB12sH4s", part | (0x40 if part == count else 0), raw[:10], 0x0F, 0, checksum,
                               raw[10:22], 0, raw[22:26])
        return out

    def folder(content, head):
        body = head
        for number, (name, child) in enumerate(content.items()):
            short = (b"F%07d" % number) + b"   "
            body += long_entries(name, short)
            if isinstance(child, dict):
                # "." and ".." name clusters that are not known yet; the reader skips both
                inside = folder(child, entry(b".          ", 0x10, 0, 0) + entry(b"..         ", 0x10, 0, 0))
                body += entry(short, 0x10, store(inside), 0)
            else:
                body += entry(short, 0x20, store(child) if child else 0, len(child))
        return body

    # the root folder is built last and needs its cluster in the boot sector
    root = store(folder(tree, entry(label.encode().ljust(11), 0x08, 0, 0)))
    assert len(fat) <= (total - data), "the files do not fit"
    boot = bytearray(SECTOR)
    boot[0:3] = b"\xeb\x58\x90"
    struct.pack_into("<HBHB", boot, 11, SECTOR, 1, RESERVED, 2)
    struct.pack_into("<I", boot, 32, total)
    struct.pack_into("<IHHIH", boot, 36, fat_sectors, 0, 0, root, 1)
    boot[66] = 0x29
    boot[71:90] = label.encode().ljust(11) + b"FAT32   "
    boot[510:512] = b"\x55\xaa"
    info = bytearray(SECTOR)
    struct.pack_into("<I", info, 0, 0x41615252)
    struct.pack_into("<III", info, 484, 0x61417272, total - data - (len(fat) - 2), len(fat))
    info[510:512] = b"\x55\xaa"
    table = struct.pack("<%dI" % len(fat), *fat)
    mbr = bytearray(SECTOR)
    mbr[446:462] = struct.pack("<B3sB3sII", 0, b"\0\x02\0", 0x0C, b"\xfe\xff\xff", FIRST, total)
    mbr[510:512] = b"\x55\xaa"
    with open(path, "wb") as f:
        f.truncate(size_mb * 1024 * 1024)
        f.write(mbr)
        start = FIRST * SECTOR
        f.seek(start)
        f.write(boot + info)
        for copy in range(2):
            f.seek(start + (RESERVED + copy * fat_sectors) * SECTOR)
            f.write(table)
        for number, content in clusters.items():
            f.seek(start + (data + number - 2) * SECTOR)
            f.write(content)
