#!/usr/bin/env python3
"""Rebuild this directory from the dav1d repository: the decoder in C and its ARM64 assembly, unmodified.

    python3 third_party/dav1d/vendor.py

Needs git. The release tag is cloned from github.com/videolan/dav1d (the official mirror) into a temporary directory
and must be the commit named below. config/ is written by hand and stays. To move to a new version: change VERSION
and COMMIT, run this script, compare the names in config/config.h with the new meson.build, add what the compiler or
the linker of rust/videodec then misses, and run its tests.
"""
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

VERSION = "1.5.4"
COMMIT = "54706fc6bc0cdecab7e9593974a4039cc038fca7"
REPOSITORY = "https://github.com/videolan/dav1d"
HERE = Path(__file__).resolve().parent
# compiled once
SOURCES = """cdf cpu ctx data decode dequant_tables getbits intra_edge itx_1d lf_mask lib log mem msac obu pal picture
    qm ref refmvs scan tables thread_task warpmv wedge"""
# compiled twice, for 8 bits and for more
TEMPLATES = """cdef_apply cdef fg_apply filmgrain ipred_prepare ipred itx lf_apply loopfilter looprestoration lr_apply
    mc recon"""
ASSEMBLY = """cdef cdef16 cdef_tmpl filmgrain filmgrain16 ipred ipred16 itx itx16 loopfilter loopfilter16
    looprestoration looprestoration16 looprestoration_common looprestoration_tmpl mc mc16 msac refmvs util"""


def main():
    with tempfile.TemporaryDirectory() as tmp:
        subprocess.run(["git", "clone", "-q", "-c", "advice.detachedHead=false", "--depth", "1", "--branch", VERSION,
                        REPOSITORY, tmp], check=True)
        commit = subprocess.run(["git", "-C", tmp, "rev-parse", "HEAD"], check=True, capture_output=True, text=True)
        if commit.stdout.strip() != COMMIT:
            sys.exit(f"{VERSION} is {commit.stdout.strip()}, expected {COMMIT}")
        root = Path(tmp)
        wanted = [root / "COPYING", root / "src/arm/asm.S", root / "src/arm/cpu.c"]
        wanted += [root / f"src/{n}.c" for n in SOURCES.split()]
        wanted += [root / f"src/{n}_tmpl.c" for n in TEMPLATES.split()]
        wanted += [root / f"src/arm/64/{n}.S" for n in ASSEMBLY.split()]
        for pattern in ("src/*.h", "src/arm/*.h", "include/common/*.h", "include/dav1d/*.h"):
            wanted += sorted(root.glob(pattern))
        for d in ("src", "include"):
            shutil.rmtree(HERE / d, ignore_errors=True)
        for path in wanted:
            target = HERE / path.relative_to(root)
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(path, target)
    print(f"{len(wanted)} files")


if __name__ == "__main__":
    main()
