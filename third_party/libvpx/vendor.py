#!/usr/bin/env python3
"""Rebuild this directory from the libvpx repository: the VP8 and VP9 decoders and the VP8 encoder, unmodified.

    python3 third_party/libvpx/vendor.py

Needs git, perl and make. The release tag is cloned from github.com/webmproject/libvpx into a temporary directory and
must be the commit named below. libvpx's own configure script then writes the file list and the headers of config/:
config/neon for ARM64, config/c for every other machine. To move to a new version: change VERSION and COMMIT, run this
script and the tests of rust/videodec.
"""
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

VERSION = "v1.15.2"
COMMIT = "d168454ecd099805c675d4a98c66f4891373302a"
REPOSITORY = "https://github.com/webmproject/libvpx"
HERE = Path(__file__).resolve().parent
# external-build: do not look at this machine's compiler
OPTIONS = """--enable-external-build --disable-examples --disable-tools --disable-docs --disable-unit-tests
    --disable-webm-io --disable-libyuv --enable-vp8-encoder --disable-vp9-encoder --disable-postproc
    --disable-vp9-postproc --disable-runtime-cpu-detect --enable-multithread --enable-vp9-highbitdepth
    --size-limit=16384x16384""".split()
CONFIGS = {
    "c": ["--target=generic-gnu"],
    "neon": ["--target=arm64-linux-gcc", "--disable-neon-dotprod", "--disable-neon-i8mm", "--disable-sve",
             "--disable-sve2"],
}
RTCD = ["vp8_rtcd.h", "vp9_rtcd.h", "vpx_dsp_rtcd.h", "vpx_scale_rtcd.h"]
# listed by libvpx, used only by its tools
UNUSED = {"vpx_util/vpx_write_yuv_frame.c", "vpx_util/vpx_write_yuv_frame.h"}


def run(*command, **options):
    return subprocess.run(command, check=True, capture_output=True, text=True, **options).stdout


def with_headers(root, files):
    """The files and everything they include: libvpx's list leaves some headers out."""
    found, todo = set(files), list(files)
    while todo:
        for name in re.findall(r'^\s*#\s*include "(?:\./)?(.+?)"', (root / todo.pop()).read_text(), re.M):
            if name not in found and (root / name).is_file():
                found.add(name)
                todo.append(name)
    return found


def main():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "libvpx"
        run("git", "clone", "-q", "-c", "advice.detachedHead=false", "--depth", "1", "--branch", VERSION, REPOSITORY,
            str(root))
        commit = run("git", "-C", str(root), "rev-parse", "HEAD").strip()
        if commit != COMMIT:
            sys.exit(f"{VERSION} is {commit}, expected {COMMIT}")
        for d in ("config", "vp8", "vp9", "vpx", "vpx_dsp", "vpx_mem", "vpx_ports", "vpx_scale", "vpx_util"):
            shutil.rmtree(HERE / d, ignore_errors=True)
        wanted = {"LICENSE", "PATENTS", "AUTHORS"}
        for name, options in CONFIGS.items():
            build = Path(tmp) / name
            build.mkdir()
            run("../libvpx/configure", *options, *OPTIONS, cwd=build)
            run("make", "-s", "libvpx_srcs.txt", *RTCD, cwd=build)
            listed = (build / "libvpx_srcs.txt").read_text().split()
            wanted |= {f for f in listed if f.endswith((".c", ".h")) and f != "vpx_config.c"} - UNUSED
            (HERE / "config" / name).mkdir(parents=True)
            for f in ["vpx_config.h", "vpx_config.c", "vpx_version.h", *RTCD]:
                shutil.copyfile(build / f, HERE / "config" / name / f)
        wanted = with_headers(root, wanted)
        for path in wanted:
            target = HERE / path
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(root / path, target)
    print(f"{len(wanted)} files")


if __name__ == "__main__":
    main()
