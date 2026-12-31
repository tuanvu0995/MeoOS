#!/usr/bin/env python3
"""Grow a MeoOS disk image, after making sure that whatever can boot it can still read it.

    tools/disk-grow.py --senfs <senfs tool> --kernel <kernel> <disk.img> <size>

A grown SenFS volume is not mounted by a system from before growing (senfs/docs/senfs-tool.md section 2.1), and
such a system would start without files or accounts. A system that can read one holds the string MARKER
(fs/senfs_drv.c); there is nothing else to tell them apart by, so no marker means no.

* A/B disk (tools/c3update.py disk): every slot that the loader could start must hold the marker. A slot without a
  complete image cannot be started and does not count.
* Any other disk: it has no system of its own, so the kernel that will be run with it is looked at (--kernel).

Nothing is written unless all of that holds. Only the standard library. Used by 'make disk-grow'."""
import argparse, hashlib, os, subprocess, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import c3update
import c3version

MARKER = b"senfs-reads:grown"

def refuse(why):
    sys.exit("disk-grow: nothing was changed. " + why)

def slot_system(f, offset, slot_size):
    """The system image of a slot as the loader would accept it, or None."""
    f.seek(offset)
    head = f.read(c3update.HDR_SIZE)
    h = c3update.parse_image(head)
    if not h or h["payload_size"] > slot_size - c3update.HDR_SIZE:
        return None
    payload = f.read(h["payload_size"])
    if len(payload) != h["payload_size"] or hashlib.sha256(payload).digest() != h["sha256"]:
        return None
    return h["version"], payload

def check_ab(path, sb):
    found = 0
    with open(path, "rb") as f:
        for name, offset in zip("AB", sb["slot_off"]):
            system = slot_system(f, offset, sb["slot_size"])
            if not system:
                print("slot %s: no complete system, the loader cannot start it" % name)
                continue
            found += 1
            if MARKER not in system[1]:
                refuse("Slot %s holds a system (version %s) that cannot read a grown volume; a start from it, also by a "
                       "rollback, would come up without the files. Install a current system update twice, so that "
                       "both slots hold one, then run this again." % (name, c3version.text(system[0])))
            print("slot %s: version %s reads grown volumes" % (name, c3version.text(system[0])))
    if not found:
        refuse("Neither slot holds a complete system.")

def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--senfs", required=True, help="the senfs tool")
    ap.add_argument("--kernel", required=True, help="the kernel that a disk without system slots is run with")
    ap.add_argument("disk")
    ap.add_argument("size", help="as for 'senfs grow', e.g. 2048M")
    a = ap.parse_args()
    try:
        with open(a.disk, "rb") as f:
            first = f.read(c3update.BLOCK)
        if first.startswith(c3update.SUPER_MAGIC):
            sb = c3update.parse_super(first)
            if not sb:
                refuse("The A/B superblock of %s is damaged." % a.disk)
            check_ab(a.disk, sb)
        elif first.startswith(c3update.SUPER_MAGIC_V1):
            refuse(c3update.old_format_message(a.disk))
        else:
            if not os.path.isfile(a.kernel):
                refuse("%s has no system on it, and the kernel it is run with is not at %s: build it first, or name "
                       "it with KERNEL=." % (a.disk, a.kernel))
            with open(a.kernel, "rb") as f:
                if MARKER not in f.read():
                    refuse("The kernel %s cannot read a grown volume: build a current one, or name the kernel that "
                           "this disk is run with (KERNEL=)." % a.kernel)
    except OSError as e:
        refuse(str(e))
    sys.stdout.flush()
    sys.exit(subprocess.call([a.senfs, "grow", a.disk, a.size]))

if __name__ == "__main__":
    main()
