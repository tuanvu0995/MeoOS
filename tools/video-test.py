#!/usr/bin/env python3
"""Compare the videodec crate with FFmpeg: every pixel of short AV1, VP9 and VP8 clips.

Makes the clips with the ffmpeg command (sizes, bit depths and colour formats, film grain, tiles), decodes
them with rust/videodec's example `decode`, once without threads and once with four, and with FFmpeg, and compares the
checksums. Runs on the host; needs cargo
and ffmpeg with libaom, libsvtav1 and libvpx.

    python3 tools/video-test.py [--dir DIR]
    python3 tools/video-test.py --target aarch64-unknown-linux-gnu --runner "qemu-aarch64-static -L /usr/aarch64-linux-gnu"

The second form checks the NEON code on another machine. It needs the target's linker in cargo's settings and its
compiler in VIDEODEC_CC.
"""
import argparse
import hashlib
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import hostsdk  # noqa: F401  (SDKROOT on macOS)

ROOT = Path(__file__).resolve().parent.parent
CRATE = ROOT / "rust/videodec"
AOM = "-c:v libaom-av1 -cpu-used 8"
VP9 = "-c:v libvpx-vp9 -cpu-used 8 -deadline realtime"
VP8 = "-c:v libvpx -cpu-used 8 -deadline realtime"
CLIPS = {
    "av1.mp4": ("640x360", f"{AOM}"),
    "av1_svt.mkv": ("1280x720", "-c:v libsvtav1 -preset 10"),
    "av1_tiny.mkv": ("35x17", f"{AOM}"),
    "av1_10bit.mkv": ("322x242", f"{AOM} -pix_fmt yuv420p10le"),
    "av1_422_10bit.mkv": ("322x242", f"{AOM} -pix_fmt yuv422p10le"),
    "av1_444.mkv": ("322x242", f"{AOM} -pix_fmt yuv444p"),
    "av1_grey.mkv": ("322x242", f"{AOM} -pix_fmt gray"),
    "av1_grey_10bit.mkv": ("322x242", f"{AOM} -pix_fmt gray10le"),
    "av1_grain.mkv": ("640x360", f"{AOM} -denoise-noise-level 25"),
    "av1_tiles.mkv": ("1280x720", f"{AOM} -tiles 2x2"),
    "vp9.webm": ("640x360", VP9),
    "vp9_tiles.webm": ("1280x720", f"{VP9} -tile-columns 2 -frame-parallel 1"),
    "vp9_alt_ref.webm": ("640x360", "-c:v libvpx-vp9 -deadline good -cpu-used 5 -lag-in-frames 16 -auto-alt-ref 1"),
    "vp9_tiny.webm": ("35x17", VP9),
    "vp9_10bit.webm": ("322x242", f"{VP9} -pix_fmt yuv420p10le"),
    "vp9_422.webm": ("322x242", f"{VP9} -pix_fmt yuv422p"),
    "vp9_440.webm": ("322x242", f"{VP9} -pix_fmt yuv440p"),
    "vp9_444_12bit.webm": ("322x242", f"{VP9} -pix_fmt yuv444p12le"),
    "vp9_lossless.webm": ("322x242", "-c:v libvpx-vp9 -cpu-used 8 -lossless 1"),
    "vp8.webm": ("640x360", VP8),
    "vp8_tiny.webm": ("35x17", VP8),
    "vp8_alt_ref.webm": ("640x360", "-c:v libvpx -deadline good -cpu-used 5 -lag-in-frames 16 -auto-alt-ref 1"),
}


def make(path, size, options):
    if not path.exists():
        subprocess.run(["ffmpeg", "-v", "error", "-y", "-f", "lavfi", "-i", f"testsrc2=size={size}:rate=30:duration=1",
                        "-vf", "noise=alls=4:allf=t", *options.split(), str(path)], check=True, capture_output=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--dir", type=Path, help="keep the clips here")
    parser.add_argument("--target", help="build for this Rust target")
    parser.add_argument("--runner", default="", help="command that runs the target's programs")
    args = parser.parse_args()
    target = ["--target", args.target] if args.target else []
    subprocess.run(["cargo", "build", "-q", "--release", "--example", "decode", *target], cwd=CRATE, check=True)
    decode = CRATE / "target" / (args.target or "") / "release/examples/decode"

    def check(name):
        path = folder / name
        make(path, *CLIPS[name])
        ours = [subprocess.run([*args.runner.split(), str(decode), "--threads", str(n), "--raw", str(path)],
                               capture_output=True) for n in (1, 4)]
        theirs = subprocess.run(["ffmpeg", "-v", "error", "-i", str(path), "-map", "0:v:0", "-fps_mode", "passthrough",
                                 "-f", "rawvideo", "-"], check=True, capture_output=True).stdout
        same = len(theirs) > 0 and all(hashlib.md5(o.stdout).digest() == hashlib.md5(theirs).digest() for o in ours)
        return name, same, ours[-1].stderr.decode().strip()

    with tempfile.TemporaryDirectory() as tmp:
        folder = args.dir or Path(tmp)
        folder.mkdir(parents=True, exist_ok=True)
        with ThreadPoolExecutor(4) as pool:
            results = list(pool.map(check, CLIPS))
    for name, same, note in results:
        print(f"{'ok  ' if same else 'FAIL'} {name:20} {note}")
    sys.exit(0 if all(same for _, same, _ in results) else 1)


if __name__ == "__main__":
    main()
