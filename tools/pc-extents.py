#!/usr/bin/env python3
"""List what has to be on the boot stick of a PC, with its content, from the sparse image of the whole stick
(docs/system/stick-layout.md, "What is written when").

    tools/pc-extents.py senos-pc.img senos-pc.ext

The list is made from the structures, not from the non-zero parts of the image, so that nothing stale stays on a
stick where the image has zeros: the protective MBR and both copies of the GPT; of the system partition the
reserved sectors, both FATs and every sector of every cluster in use; of the data partition the blocks in which a
SenFS mount looks for a superblock (and the first tree nodes beside them), and every other block with content.
Reads and writes files only.

The extent file (little endian): "SENOSEXT", u32 version (1), u32 number of extents, u64 sectors of the disk;
then per extent u64 first sector and u64 sector count, in rising order without overlap; then their data."""
import os, stat, struct, sys, uuid

SECTOR = 512
BLOCK = 4096
MAGIC, VERSION = b"SENOSEXT", 1
ESP_TYPE = uuid.UUID("c12a7328-f81f-11d2-ba4b-00a0c93ec93b").bytes_le
C3OS_TYPE = uuid.UUID("18443b15-07ab-4dae-8991-ee8e8c72ff56").bytes_le
SYSTEM_TYPE = uuid.UUID("c7bf1400-0db5-412f-af09-97a091c39994").bytes_le        # reserved: nothing in it is written
GPT_SECTORS = 34                        # MBR, header, 128 entries of 128 bytes
CHUNK = 1 << 20


def fail(message):
    sys.exit("pc-extents: " + message)


def merge(ranges):
    """(first, count) pairs in any order -> sorted, joined where they touch or overlap."""
    out = []
    for first, count in sorted(ranges):
        if out and first <= out[-1][0] + out[-1][1]:
            out[-1][1] = max(out[-1][1], first + count - out[-1][0])
        else:
            out.append([first, count])
    return [(f, c) for f, c in out]


def partitions(read):
    head = read(1, 1)
    if head[:8] != b"EFI PART":
        fail("no GPT in the image")
    lba, count, size = struct.unpack_from("<QII", head, 72)
    if (lba, count, size) != (2, 128, 128):
        fail("not a partition table made by tools/mkgpt.py")
    table = read(2, 32)
    found = {}
    for i in range(count):
        e = table[i * size:(i + 1) * size]
        if e[:16] != bytes(16):
            first, last, attributes = struct.unpack_from("<QQQ", e, 32)
            found[e[:16]] = (first, last - first + 1, attributes)
    if set(found) - {SYSTEM_TYPE} != {ESP_TYPE, C3OS_TYPE}:
        fail("the image does not have a system and a data partition and nothing else but the reserved one")
    return found


def fat_ranges(read, first, sectors):
    boot = read(first, 1)
    sector, spc, reserved, nfats = struct.unpack_from("<HBHB", boot, 11)
    fat_sectors, = struct.unpack_from("<I", boot, 36)
    if boot[510:512] != b"\x55\xaa" or sector != SECTOR or not spc or not reserved or nfats != 2 or not fat_sectors:
        fail("the system partition is not the FAT32 volume tools/mkesp.py makes")
    data = reserved + nfats * fat_sectors
    clusters = (sectors - data) // spc
    fat = read(first + reserved, fat_sectors)
    if fat != read(first + reserved + fat_sectors, fat_sectors):
        fail("the two FATs differ")
    used = [i for i, (v,) in enumerate(struct.iter_unpack("<I", fat[:(clusters + 2) * 4])) if i >= 2 and v]
    return [(first, data)] + [(first + data + (c - 2) * spc, spc) for c in used]


def volume_ranges(f, first, sectors):
    """Block 0 to 11 and the 4 superblock slots at half of the volume, zero or not; all else that is not zero."""
    per = BLOCK // SECTOR
    total = sectors // per
    base = first * SECTOR
    slots = [1, 2, 3, 4] + [total // 2 + i for i in range(4)]
    if not any(os.pread(f.fileno(), 8, base + b * BLOCK) == b"SenFS sb" for b in slots):
        fail("the data partition holds no SenFS volume")
    ranges = [(first, 12 * per), (first + total // 2 * per, 4 * per)]
    at, end = base, base + total * BLOCK
    while at < end:
        try:
            at = os.lseek(f.fileno(), at, os.SEEK_DATA)
        except OSError:                 # nothing but a hole up to the end
            break
        stop = min(os.lseek(f.fileno(), at, os.SEEK_HOLE), end)
        at = base + (at - base) // BLOCK * BLOCK
        while at < stop:
            piece = os.pread(f.fileno(), min(CHUNK, end - at), at)
            for o in range(0, len(piece), BLOCK):
                if piece[o:o + BLOCK].count(0) != BLOCK:
                    ranges.append(((at + o) // SECTOR, per))
            at += len(piece)
    return ranges


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    image, output = sys.argv[1:]
    if not stat.S_ISREG(os.stat(image).st_mode) or (os.path.exists(output) and not os.path.isfile(output)):
        fail("this tool reads and writes plain files only")
    with open(image, "rb") as f:
        size = os.fstat(f.fileno()).st_size
        total = size // SECTOR
        read = lambda lba, n: os.pread(f.fileno(), n * SECTOR, lba * SECTOR)
        found = partitions(read)
        esp_first, esp_n, _ = found[ESP_TYPE]
        data_first, data_n, attributes = found[C3OS_TYPE]
        if size % SECTOR or attributes:
            fail("not the image of a whole stick (tools/mkgpt.py --disk-sectors)")
        extents = merge([(0, GPT_SECTORS), (total - (GPT_SECTORS - 1), GPT_SECTORS - 1)] +
                        fat_ranges(read, esp_first, esp_n) + volume_ranges(f, data_first, data_n))
        with open(output, "wb") as out:
            out.write(struct.pack("<8sIIQ", MAGIC, VERSION, len(extents), total))
            for first, count in extents:
                out.write(struct.pack("<QQ", first, count))
            for first, count in extents:
                while count:
                    n = min(count, CHUNK // SECTOR)
                    out.write(read(first, n))
                    first, count = first + n, count - n
    print("%s: %d extents, %d KB to write" % (output, len(extents), sum(c for _, c in extents) // 2))


if __name__ == "__main__":
    main()
