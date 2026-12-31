#!/usr/bin/env python3
"""Makes the files of the tests: 1.5 s of a computed tone (the formula is in tests/songs.rs too). Needs ffmpeg with
libopus.

    python3 make.py        writes the files next to this script
"""
import math
import struct
import subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent
COVER = HERE / "../../../audiodec/tests/fixtures/cover.png"
RATE = 48000
FRAMES = 72000
TAGS = {"title": "Đêm trắng", "artist": "Mai Harbour", "album": "Paper Boats", "album_artist": "Various",
        "genre": "Pop", "date": "2024-05-01", "track": "3/12", "disc": "1/2", "compilation": "1"}


def main():
    pcm = b"".join(struct.pack("<hh", *(int(9000 * math.sin(i * f + i * i * 2e-7)) for f in (0.05, 0.08)))
                   for i in range(FRAMES))
    source = ["ffmpeg", "-v", "error", "-y", "-f", "s16le", "-ar", str(RATE), "-ac", "2", "-i", "-"]
    tags = [x for k, v in TAGS.items() for x in ("-metadata", f"{k}={v}")]
    cover = ["-i", str(COVER), "-map", "0", "-map", "1", "-c:v", "copy", "-disposition:v", "attached_pic"]
    for name, options in {
        "tagged.m4a": [*cover, "-c:a", "libopus", "-b:a", "128k", *tags, "-f", "mp4"],
        "opus.mp4": ["-c:a", "libopus"],
        "flac.mkv": ["-c:a", "flac"],
        "alac.m4a": ["-c:a", "alac", "-t", "0.1"],
    }.items():
        subprocess.run([*source, *options, str(HERE / name)], input=pcm, check=True)


if __name__ == "__main__":
    main()
