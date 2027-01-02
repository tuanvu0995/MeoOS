#!/usr/bin/env python3
"""Tests of the firmware folder of tools/pc-data.py (PC_FIRMWARE): `python3 tools/pc_data_test.py`.

The SenFS tool is replaced by a script that records its arguments, so nothing has to be built. With a built
senfs/build/senfs the files are also read back from a real volume."""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PC_DATA = ROOT / "tools" / "pc-data.py"
SENFS = ROOT / "senfs" / "build" / "senfs"
failed = 0


def check(what, ok, detail=""):
    global failed
    print(("ok   " if ok else "FAIL ") + what)
    if not ok:
        failed += 1
        print("     " + detail)


def run(senfs, out, *options):
    return subprocess.run([sys.executable, str(PC_DATA), "--senfs", str(senfs), *options, str(out)],
                          capture_output=True, text=True)


def main():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        calls, out = tmp / "calls", tmp / "out.img"
        fake = tmp / "fake-senfs"
        fake.write_text(f"#!/bin/sh\necho \"$*\" >> '{calls}'\n")
        fake.chmod(0o755)

        def puts(*options):
            calls.write_text("")
            done = run(fake, out, *options)
            return done, [line.split() for line in calls.read_text().splitlines() if line.startswith("put ")]

        done, made = puts()
        check("without a folder nothing is added", done.returncode == 0 and not made, done.stderr)

        fw = tmp / "fw"
        (fw / "brcm").mkdir(parents=True)
        (fw / "brcm" / "a.bin").write_bytes(b"firmware")
        (fw / "top.bin").write_bytes(bytes(100) + b"x")
        done, made = puts("--firmware", str(fw))
        want = [["put", str(out), str(fw / "brcm" / "a.bin"), "/data/firmware/brcm/a.bin", "--parents", "--mode", "644"],
                ["put", str(out), str(fw / "top.bin"), "/data/firmware/top.bin", "--parents", "--mode", "644"]]
        check("every file goes under /data/firmware/", done.returncode == 0 and made == want, done.stderr + str(made))

        def refused(what, folder, word):
            done, made = puts("--firmware", str(folder))
            check(what, done.returncode != 0 and word in done.stderr and not made and not calls.read_text(),
                  done.stderr)

        (tmp / "empty" / "sub").mkdir(parents=True)
        refused("a folder without files is refused", tmp / "empty", "no files")
        refused("a folder that does not exist is refused", tmp / "none", "No such file")
        refused("a file in place of the folder is refused", fw / "top.bin", "not a folder")
        (tmp / "to-fw").symlink_to(fw)
        refused("a link to the folder is refused", tmp / "to-fw", "not a folder")
        refused("a folder of the source tree is refused", ROOT / "docs", "outside the source tree")

        link = fw / "brcm" / "link.bin"
        link.symlink_to(fw / "top.bin")
        refused("a link to a file is refused", fw, "links are refused")
        link.unlink()
        link.symlink_to(fw / "brcm")
        refused("a link to a folder is refused", fw, "links are refused")
        link.unlink()
        os.mkfifo(fw / "pipe")
        refused("what is not a plain file is refused", fw, "not a plain file")
        (fw / "pipe").unlink()
        (fw / "zero.bin").write_bytes(b"x" * 4096 + bytes(4096) + b"x")
        refused("a file with a block of zeros is refused", fw, "block of zeros")
        (fw / "zero.bin").unlink()

        if SENFS.exists():
            done = run(SENFS, out, "--size", "16M", "--firmware", str(fw))
            back = subprocess.run([str(SENFS), "cat", str(out), "/data/firmware/brcm/a.bin"], capture_output=True)
            check("the file reads back from a real volume", done.returncode == 0 and back.stdout == b"firmware",
                  done.stderr + back.stderr.decode(errors="replace"))
        else:
            print("skip the read back from a real volume: senfs/build/senfs is not built")

    print(f"pc_data_test: {failed} failed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
