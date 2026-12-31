#!/usr/bin/env python3
"""Makes the audio files of the tests. Needs ffmpeg with libmp3lame, libvorbis and libopus.

    python3 make.py        writes the files next to this script

The sound is computed here and, with the same formula, in tests/common/mod.rs, so that the tests can compare what
they decode with the original. `cover.png` is a 1x1 picture. The files are ours; no recording is involved.
"""
import math
import struct
import subprocess
import tempfile
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent
RATE = 44100
FRAMES = 66150  # 1.5 s
TAGS = {
    "title": "Đêm trắng", "artist": "Mai Harbour", "album": "Paper Boats", "album_artist": "Various",
    "genre": "Folk", "date": "2024", "track": "3/9", "disc": "1/2",
}


def sample(frame, right):
    """Two tones that swell, so that every place of the sound is different."""
    t = frame / RATE
    a, b = (523.25, 1870.0) if right else (440.0, 1310.0)
    level = 0.3 + 0.2 * math.sin(2 * math.pi * 1.7 * t)
    return level * (math.sin(2 * math.pi * a * t) + 0.5 * math.sin(2 * math.pi * b * t))


def png():
    def chunk(name, data):
        return struct.pack(">I", len(data)) + name + data + struct.pack(">I", zlib.crc32(name + data))

    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", 1, 1, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(b"\0\xc9\x8f\xb0")) + chunk(b"IEND", b""))


def main():
    pcm = b"".join(struct.pack("<hh", *(round(32767 * sample(i, r)) for r in (0, 1))) for i in range(FRAMES))
    (HERE / "cover.png").write_bytes(png())
    tags = [x for k, v in TAGS.items() for x in ("-metadata", f"{k}={v}")]
    cover = ["-i", str(HERE / "cover.png"), "-map", "0:a", "-map", "1:v", "-c:v", "copy", "-disposition:v",
             "attached_pic"]
    outputs = {
        "tone.mp3": [*cover, *tags, "-c:a", "libmp3lame", "-b:a", "128k", "-id3v2_version", "3", "-write_id3v1", "1"],
        "vbr-mono.mp3": ["-c:a", "libmp3lame", "-q:a", "6", "-ac", "1", "-id3v2_version", "4", "-metadata",
                         "title=Mono"],
        "tone.flac": [*cover, *tags, "-c:a", "flac"],
        "tone24.flac": ["-c:a", "flac", "-sample_fmt", "s32", "-bits_per_raw_sample", "24", "-t", "0.5"],
        "tone.ogg": [*tags, "-c:a", "libvorbis", "-q:a", "3", "-page_duration", "200000"],
        "tone.opus": [*tags, "-c:a", "libopus", "-b:a", "64k", "-page_duration", "200000"],
        "surround.ogg": ["-c:a", "libvorbis", "-q:a", "0", "-ac", "6", "-t", "0.5"],
        "alaw.wav": ["-c:a", "pcm_alaw", "-t", "0.2"],
        "tagged.wav": [*tags, "-c:a", "pcm_s24le", "-t", "0.1"],
    }
    with tempfile.NamedTemporaryFile(suffix=".raw") as raw:
        raw.write(pcm)
        raw.flush()
        for name, args in outputs.items():
            subprocess.run(["ffmpeg", "-v", "error", "-y", "-f", "s16le", "-ar", str(RATE), "-ac", "2", "-i", raw.name,
                            *args, "-fflags", "+bitexact", "-flags:a", "+bitexact", str(HERE / name)], check=True)


if __name__ == "__main__":
    main()
