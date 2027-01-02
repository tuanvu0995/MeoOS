#!/usr/bin/env python3
"""Format the EFI system partition of a GPT disk image as FAT32 and put files into it.

    mkesp.py stick.img EFI/BOOT/BOOTX64.EFI=build-amd64/c3os.bin [more/PATH.EXT=file ...]

The image comes from tools/mkgpt.py; this fills the partition that mkgpt leaves empty. Names must be 8.3
(what firmware needs: \\EFI\\BOOT\\BOOTX64.EFI). Clusters are 32 KB where the partition is large enough for FAT32 with them
(2.2 GB and up, as on the boot stick of docs/system/stick-layout.md), else one sector. Both FATs and every sector of
every file are written, zeros included.
"zero:KB" as the file makes one of that size filled with zeros (the kernel's log file). Writes into the image FILE only, never to a device."""
import os, stat, struct, sys, uuid

SECTOR = 512
ESP_TYPE = uuid.UUID("c12a7328-f81f-11d2-ba4b-00a0c93ec93b").bytes_le
RESERVED, NFATS = 32, 2
MIN_CLUSTERS = 65525                    # fewer and the volume is not FAT32
LARGE_SPC = 64                          # 32 KB clusters


def find_esp(img):
    """(first sector, sector count) of the first EFI system partition in the GPT."""
    img.seek(SECTOR)
    h = img.read(SECTOR)
    if h[:8] != b"EFI PART":
        sys.exit("no GPT in the image")
    entries_lba, count, size = struct.unpack_from("<QII", h, 72)
    img.seek(entries_lba * SECTOR)
    for _ in range(count):
        e = img.read(size)
        first, last = struct.unpack_from("<QQ", e, 32)
        if e[:16] == ESP_TYPE:
            return first, last - first + 1
    sys.exit("the image has no EFI system partition")


def name83(name):
    base, _, ext = name.upper().partition(".")
    if not 0 < len(base) <= 8 or len(ext) > 3 or not (base + ext).isalnum():
        sys.exit(f"{name}: not an 8.3 name")
    return base.ljust(8).encode() + ext.ljust(3).encode()


class Fat32:
    def __init__(self, sectors):
        self.sectors = sectors
        # one sector per cluster keeps a 64 MB partition above FAT32's minimum
        self.spc = LARGE_SPC if sectors // LARGE_SPC > MIN_CLUSTERS + 4096 else 1
        self.cluster = self.spc * SECTOR
        self.fat_sectors = (sectors - RESERVED) * 4 // (self.cluster + 4 * NFATS) + 1
        self.data_start = RESERVED + NFATS * self.fat_sectors
        self.clusters = (sectors - self.data_start) // self.spc
        if self.clusters < MIN_CLUSTERS:
            sys.exit("the EFI system partition is too small for FAT32 (needs about 34 MB)")
        self.fat = [0x0FFFFFF8, 0x0FFFFFFF]
        self.data = {}                                  # cluster -> bytes
        self.dirs = {"": self.alloc(b"")}               # path -> first cluster; the root is cluster 2
        self.entries = {"": []}

    def alloc(self, content):
        n = max(1, (len(content) + self.cluster - 1) // self.cluster)
        first = len(self.fat)
        if first + n - 2 > self.clusters:
            sys.exit("the files do not fit into the EFI system partition")
        for i in range(n):
            self.fat.append(first + i + 1 if i + 1 < n else 0x0FFFFFFF)
            self.data[first + i] = content[i * self.cluster:(i + 1) * self.cluster]
        return first

    def entry(self, name, attr, cluster, size):
        return struct.pack("<11sBBBHHHHHHHI", name, attr, 0, 0, 0, 0x21, 0x21, cluster >> 16, 0, 0x21, cluster & 0xFFFF, size)

    def mkdir(self, path):
        if path in self.dirs:
            return
        parent, _, name = path.rpartition("/")
        self.mkdir(parent)
        c = self.alloc(b"")
        self.dirs[path] = c
        up = 0 if parent == "" else self.dirs[parent]       # ".." of a directory in the root is cluster 0
        self.entries[path] = [self.entry(b".          ", 0x10, c, 0), self.entry(b"..         ", 0x10, up, 0)]
        self.entries[parent].append(self.entry(name83(name), 0x10, c, 0))

    def add(self, path, content):
        parent, _, name = path.strip("/").rpartition("/")
        self.mkdir(parent)
        self.entries[parent].append(self.entry(name83(name), 0x20, self.alloc(content) if content else 0, len(content)))

    def write(self, img, first):
        for path, ents in self.entries.items():
            if len(ents) * 32 > SECTOR:                 # a directory is one cluster
                sys.exit("too many entries in one directory")
            self.data[self.dirs[path]] = b"".join(ents)
        used = len(self.fat) - 2
        boot = struct.pack("<3s8sHBHBHHBHHHIIIHHIHH12sBBBI11s8s", b"\xeb\x58\x90", b"c3os    ", SECTOR, self.spc, RESERVED, NFATS, 0, 0,
                           0xF8, 0, 63, 255, first, self.sectors, self.fat_sectors, 0, 0, 2, 1, 6, b"", 0x80, 0, 0x29,
                           uuid.uuid4().int & 0xFFFFFFFF, b"EFI SYSTEM ", b"FAT32   ").ljust(510, b"\0") + b"\x55\xaa"
        info = (b"RRaA" + bytes(480) + b"rrAa" + struct.pack("<II", self.clusters - used, len(self.fat))).ljust(510, b"\0") + b"\x55\xaa"
        for lba, sec in ((0, boot), (1, info), (6, boot), (7, info)):
            img.seek((first + lba) * SECTOR)
            img.write(sec)
        table = struct.pack(f"<{len(self.fat)}I", *self.fat).ljust(self.fat_sectors * SECTOR, b"\0")
        for i in range(NFATS):
            img.seek((first + RESERVED + i * self.fat_sectors) * SECTOR)
            img.write(table)
        for c, content in self.data.items():
            img.seek((first + self.data_start + (c - 2) * self.spc) * SECTOR)
            img.write(content.ljust(self.cluster, b"\0"))


def main():
    if len(sys.argv) < 3 or any("=" not in a for a in sys.argv[2:]):
        sys.exit(__doc__)
    if not stat.S_ISREG(os.stat(sys.argv[1]).st_mode):
        sys.exit(f"{sys.argv[1]}: not a regular file; this tool writes image files only")
    with open(sys.argv[1], "r+b") as img:
        first, sectors = find_esp(img)
        fs = Fat32(sectors)
        for arg in sys.argv[2:]:
            path, _, src = arg.partition("=")
            if src.startswith("zero:"):                 # a file of that many KB of zeros, to be filled in place
                fs.add(path, bytes(int(src[5:]) * 1024))
                continue
            with open(src, "rb") as f:
                fs.add(path, f.read())
        fs.write(img, first)
    print(f"{sys.argv[1]}: EFI system partition at sector {first}, {sectors // 2048} MB, FAT32, {len(sys.argv) - 2} file(s)")


if __name__ == "__main__":
    main()
