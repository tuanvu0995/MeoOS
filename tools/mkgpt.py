#!/usr/bin/env python3
"""Wrap a MeoOS A/B disk image (tools/c3update.py disk) into a GPT disk image, as a boot stick has it:
an EFI system partition (left empty here: the UEFI loader and its image target fill it) and the MeoOS
partition that holds the A/B layout or a file system. Used for boot sticks (docs/system/stick-layout.md) and to test
USB boot (docs/drivers/usb.md).

    mkgpt.py -o stick.img [--esp-mb 64] ab-disk.img         table and partition sized by the A/B disk image
    mkgpt.py -o stick.img [--esp-mb 64] --data-mb 256       an empty partition, formatted at the first start
    mkgpt.py -o stick.img --disk-sectors N --esp-mb 4096 [--volume data.img] [--ids ids.json]
    mkgpt.py --disk-sectors N --esp-mb 4096 --layout        print first sector and sector count of the data partition

With --disk-sectors the image has the size of that disk (a sparse file), the data partition takes all that the
EFI system partition leaves, and the system never formats it by itself: --volume copies a SenFS volume of exactly
that size into it. --ids keeps the disk and partition GUIDs of one stick in a file (made on first use), so that a
later image has the same partition table. Prints the disk GUID. Writes image FILES only."""
import argparse, json, os, struct, sys, uuid, zlib

SECTOR = 512
ESP_TYPE = uuid.UUID("c12a7328-f81f-11d2-ba4b-00a0c93ec93b")
C3OS_TYPE = uuid.UUID("18443b15-07ab-4dae-8991-ee8e8c72ff56")     # USB_C3OS_PART_TYPE in drivers/usb/usb.h


# Reserved for the system's own use (docs/system/stick-layout.md): nothing formats, mounts or lists it
SYSTEM_TYPE = uuid.UUID("c7bf1400-0db5-412f-af09-97a091c39994")
ALIGN = 2048                                        # partitions start on 1 MB boundaries
FORMAT_BLANK = 1 << 48                              # USB_C3OS_ATTR_FORMAT_BLANK in drivers/usb/usb.h


def entry(ptype, unique, first, last, name, attributes=0):
    return struct.pack("<16s16sQQQ72s", ptype.bytes_le, unique.bytes_le, first, last, attributes,
                       name.encode("utf-16-le"))


def load_ids(path):
    """The GUIDs "disk", "esp" and "data": random, or those kept in the file 'path', which is made if missing."""
    ids = {k: uuid.uuid4() for k in ("disk", "esp", "data")}
    if not path:
        return ids
    try:
        with open(path, "x") as f:
            json.dump({k: str(v) for k, v in ids.items()}, f, indent=1)
            f.write("\n")
        return ids
    except FileExistsError:
        pass
    try:
        with open(path) as f:
            stored = json.load(f)
        ids = {k: uuid.UUID(stored[k]) for k in ids}
    except (OSError, ValueError, KeyError, TypeError, AttributeError) as e:
        sys.exit("mkgpt: %s does not hold the three GUIDs: %s" % (path, e))
    if len(set(ids.values())) != 3 or any(v.int == 0 for v in ids.values()):
        sys.exit("mkgpt: %s: the three GUIDs must differ and not be zero" % path)
    return ids


def copy_sparse(src, dst, offset):
    """Copy the data of the file src into dst at offset; holes and zeros stay holes."""
    size = os.fstat(src.fileno()).st_size
    at = 0
    while at < size:
        try:
            at = os.lseek(src.fileno(), at, os.SEEK_DATA)
        except OSError:                             # nothing but a hole up to the end
            break
        end = os.lseek(src.fileno(), at, os.SEEK_HOLE)
        while at < end:
            block = os.pread(src.fileno(), min(1 << 20, end - at), at)
            if not block:
                break
            if block.count(0) != len(block):
                dst.seek(offset + at)
                dst.write(block)
            at += len(block)


def header(disk_guid, this, other, entries_lba, entries_crc, last_usable):
    def pack(crc):
        return struct.pack("<8sIIIIQQQQ16sQIII", b"EFI PART", 0x10000, 92, crc, 0, this, other, 34, last_usable,
                           disk_guid.bytes_le, entries_lba, 128, 128, entries_crc)
    return pack(zlib.crc32(pack(0))).ljust(SECTOR, b"\0")


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("-o", "--output")
    ap.add_argument("--esp-mb", type=int, default=64)
    ap.add_argument("--data-mb", type=int, default=0, help="with no A/B image: an empty MeoOS partition of this size")
    ap.add_argument("--system-mb", type=int, default=0, help="a reserved system partition between the two, third entry")
    ap.add_argument("--disk-sectors", type=int, default=0, help="the size of the stick: the data partition fills it")
    ap.add_argument("--volume", help="with --disk-sectors: the file system for the data partition")
    ap.add_argument("--ids", help="file that keeps the three GUIDs")
    ap.add_argument("--layout", action="store_true", help="with --disk-sectors: print where the data partition is")
    ap.add_argument("ab_disk", nargs="?")
    a = ap.parse_args()
    if sum(map(bool, (a.ab_disk, a.data_mb, a.disk_sectors))) != 1:
        ap.error("give one of an A/B disk image, --data-mb and --disk-sectors")
    if (a.volume or a.layout) and not a.disk_sectors:
        ap.error("--volume and --layout go with --disk-sectors")
    if a.esp_mb < 1:
        ap.error("--esp-mb must be at least 1")
    if not a.output and not a.layout:
        ap.error("give -o")
    # image files only: never a device node or anything else that is not a plain file
    for path in (a.output, a.ab_disk, a.volume, a.ids):
        if path and os.path.exists(path) and not os.path.isfile(path):
            sys.exit("mkgpt: %s is not a regular file" % path)
    ab = b""
    if a.ab_disk:
        with open(a.ab_disk, "rb") as f:
            ab = f.read()
        ab += bytes(-len(ab) % 4096)
    esp_first, esp_n = ALIGN, a.esp_mb * 2048
    sys_first, sys_n = esp_first + esp_n, a.system_mb * 2048
    c3_first = sys_first + sys_n
    if a.disk_sectors:
        total = a.disk_sectors                      # 33 sectors at the end hold the second copy of the table
        c3_n = (total - 33 - c3_first) // ALIGN * ALIGN
        if c3_n < ALIGN:
            sys.exit("mkgpt: the disk is too small for this EFI system partition and a data partition")
    else:
        c3_n = len(ab) // SECTOR if a.ab_disk else a.data_mb * 2048
        total = (c3_first + c3_n + 33 + ALIGN) // ALIGN * ALIGN
    if a.layout:
        print(c3_first, c3_n)
        return
    if a.volume and os.path.getsize(a.volume) != c3_n * SECTOR:
        sys.exit("mkgpt: %s must be exactly %d bytes, the size of the data partition" % (a.volume, c3_n * SECTOR))
    ids = load_ids(a.ids)
    # Only a partition that is meant to start empty may be formatted by the system
    attributes = 0 if a.disk_sectors else FORMAT_BLANK
    entries = (entry(ESP_TYPE, ids["esp"], esp_first, esp_first + esp_n - 1, "EFI system") +
               entry(C3OS_TYPE, ids["data"], c3_first, c3_first + c3_n - 1, "c3os", attributes))
    # the last entry, so that the other two keep their numbers; its GUID follows from the disk's
    if sys_n:
        # The name keeps the old product name: it is part of the table on every stick already written, and the stick
        # writing tool refuses to update one whose table differs in any byte
        entries += entry(SYSTEM_TYPE, uuid.uuid5(ids["disk"], "system"), sys_first, sys_first + sys_n - 1, "SenOS system")
    entries = entries.ljust(128 * 128, b"\0")
    crc, guid = zlib.crc32(entries), ids["disk"]
    mbr = bytearray(SECTOR)                             # protective MBR
    mbr[446:462] = struct.pack("<B3sB3sII", 0, b"\0\x02\0", 0xEE, b"\xff\xff\xff", 1, min(total - 1, 0xFFFFFFFF))
    mbr[510:512] = b"\x55\xaa"
    with open(a.output, "wb") as f:
        f.truncate(total * SECTOR)
        f.write(mbr + header(guid, 1, total - 1, 2, crc, total - 34) + entries)
        if ab:
            f.seek(c3_first * SECTOR)
            f.write(ab)
        if a.volume:
            with open(a.volume, "rb") as src:
                copy_sparse(src, f, c3_first * SECTOR)
        f.seek((total - 33) * SECTOR)
        f.write(entries + header(guid, total - 1, 1, total - 33, crc, total - 34))
    print(f"{a.output}: {total // 2048} MB, disk GUID {guid}, ESP {a.esp_mb} MB at sector {esp_first}, "
          f"MeoOS partition {c3_n // 2048} MB at sector {c3_first}")


if __name__ == "__main__":
    main()
