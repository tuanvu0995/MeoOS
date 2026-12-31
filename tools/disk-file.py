#!/usr/bin/env python3
"""Copy one file into or out of a MeoOS disk image with the senfs tool, while no machine has the image open.

    tools/disk-file.py --senfs <tool> put <disk.img> <host file> [/path/on/the/disk]
    tools/disk-file.py --senfs <tool> get <disk.img> </path/on/the/disk> [host file]

A volume that two writers change is destroyed, and QEMU does not lock its image on every host, so this asks the
host who has the file open (lsof, else /proc) and does nothing if somebody does or if it cannot tell. Without a
second path, put stores to /data/inbox/<name> and get writes <name> in the current directory. Only the standard
library. Used by 'make put' and 'make get'."""
import argparse, glob, os, posixpath, shutil, subprocess, sys

def stop(why):
    sys.exit("disk-file: nothing was done. " + why)

def holders(path):
    """Process ids that have the file open; None if this host cannot say."""
    lsof = shutil.which("lsof")
    if lsof:
        r = subprocess.run([lsof, "-t", "--", path], capture_output=True, text=True)
        if r.returncode in (0, 1):              # 1: nobody
            return r.stdout.split()
    if not os.path.isdir("/proc/self/fd"):
        return None
    want = os.stat(path)
    found = set()
    for link in glob.glob("/proc/[0-9]*/fd/*"):
        try:
            st = os.stat(link)
        except OSError:                         # gone meanwhile, or another user's process
            continue
        if (st.st_dev, st.st_ino) == (want.st_dev, want.st_ino):
            found.add(link.split("/")[2])
    return sorted(found)

def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--senfs", required=True, help="the senfs tool")
    ap.add_argument("command", choices=("put", "get"))
    ap.add_argument("disk")
    ap.add_argument("source")
    ap.add_argument("target", nargs="?")
    a = ap.parse_args()
    if not os.path.isfile(a.disk):
        stop("There is no disk image at %s." % a.disk)
    who = holders(a.disk)
    if who is None:
        stop("This host cannot tell whether %s is in use." % a.disk)
    if who:
        stop("%s is open in process %s: stop the virtual machine first." % (a.disk, ", ".join(who)))
    if a.command == "put":
        if not os.path.isfile(a.source):
            stop("%s is not a file." % a.source)
        target = a.target or "/data/inbox/" + os.path.basename(a.source)
        args = ["put", "--parents", a.disk, a.source, target]
    else:
        target = a.target or posixpath.basename(a.source)
        args = ["get", a.disk, a.source, target]
    status = subprocess.call([a.senfs] + args)
    if not status:
        print("%s -> %s" % (a.source, target))
    sys.exit(status)

if __name__ == "__main__":
    main()
