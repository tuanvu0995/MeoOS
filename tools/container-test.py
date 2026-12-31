#!/usr/bin/env python3
"""Compare the c3container crate with FFmpeg on real files.

Makes a set of short clips with the ffmpeg command (every container, codec and layout the crate reads), then
checks that the crate finds the same packets as ffprobe (time, size, key frame, content) and that seeking lands on
the last key frame before the target. Runs on the host, needs cargo, ffmpeg and ffprobe.

Usage: container-test.py [--dir DIR] [FILE...]   with FILEs, checks those instead of the generated clips
"""
import argparse
import json
import os
import subprocess
import sys
import tempfile
import hostsdk  # noqa: F401  (SDKROOT on macOS)

CRATE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "rust", "c3container")
VIDEO = ["-f", "lavfi", "-i", "testsrc2=size=320x180:rate=25:duration=6"]
SOUND = ["-f", "lavfi", "-i", "sine=frequency=440:sample_rate=48000:duration=6"]
X264 = ["-c:v", "libx264", "-preset", "veryfast", "-g", "30", "-bf", "3", "-pix_fmt", "yuv420p"]
VP8 = ["-c:v", "libvpx", "-g", "30", "-b:v", "300k", "-deadline", "realtime"]
VP9 = ["-c:v", "libvpx-vp9", "-deadline", "realtime", "-cpu-used", "8", "-g", "30"]
SRT = "1\n00:00:01,000 --> 00:00:02,000\nOne\n\n2\n00:00:03,000 --> 00:00:04,500\nTwo\n"

CLIPS = {
    "h264_aac.mp4": X264 + ["-c:a", "aac"],
    "h264_faststart.mp4": X264 + ["-c:a", "aac", "-movflags", "+faststart"],
    "h264_ctts1.mp4": X264 + ["-c:a", "aac", "-movflags", "+negative_cts_offsets"],
    "h264_frag.mp4": X264 + ["-c:a", "aac", "-movflags", "+frag_keyframe+empty_moov+default_base_moof"],
    "h264_frag_old.mp4": X264 + ["-c:a", "aac", "-movflags", "+frag_keyframe+empty_moov"],
    "h264_hybrid.mp4": X264 + ["-c:a", "aac", "-movflags", "+frag_keyframe"],
    "h264_dash.mp4": X264 + ["-c:a", "aac", "-movflags", "+dash+separate_moof+frag_keyframe+empty_moov"],
    "h265.mp4": ["-c:v", "libx265", "-preset", "ultrafast", "-x265-params", "log-level=error:keyint=30",
                 "-c:a", "libmp3lame"],
    "av1_opus.mp4": ["-c:v", "libsvtav1", "-preset", "12", "-g", "30", "-c:a", "libopus"],
    "vp9_flac.mp4": VP9 + ["-c:a", "flac"],
    "h264_pcm.mov": X264 + ["-c:a", "pcm_s16le"],
    "h264_pcm24.mov": X264 + ["-c:a", "pcm_s24be"],
    "h264_aac.mov": X264 + ["-c:a", "aac"],
    "h264_text.mp4": X264 + ["-c:a", "aac", "-c:s", "mov_text"],
    "vp8_opus.webm": VP8 + ["-c:a", "libopus"],
    "vp8_vorbis.webm": VP8 + ["-c:a", "libvorbis"],
    "vp8_live.webm": VP8 + ["-an", "-live", "1", "-f", "webm"],
    "vp9_text.webm": VP9 + ["-c:a", "libopus", "-c:s", "webvtt"],
    "h264_ac3.mkv": X264 + ["-c:a", "ac3", "-c:s", "srt"],
    "h264_ass.mkv": X264 + ["-c:a", "flac", "-c:s", "ass"],
    "h264_pcm.mkv": X264 + ["-c:a", "pcm_s16le"],
    "h264_short_clusters.mkv": X264 + ["-c:a", "aac", "-cluster_time_limit", "200"],
    "sound.m4a": ["-vn", "-c:a", "aac"],
    "sound.mka": ["-vn", "-c:a", "libopus"],
}


def run(*cmd):
    return subprocess.run(cmd, check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE).stdout


def make(folder):
    srt = os.path.join(folder, "text.srt")
    with open(srt, "w") as f:
        f.write(SRT)
    for name, options in CLIPS.items():
        path = os.path.join(folder, name)
        if not os.path.exists(path):
            text = ["-i", srt] if "-c:s" in options else []
            maps = [] if "-vn" in options else ["-map", "0:v"]
            maps += [] if "-an" in options else ["-map", "1:a"]
            maps += ["-map", "2:s"] if text else []
            # a pipe cannot be seeked in, so a live file keeps its unknown sizes
            data = run("ffmpeg", "-v", "error", "-y", *VIDEO, *SOUND, *text, *maps, *options,
                       *(["-"] if "-live" in options else [path]))
            if data:
                with open(path, "wb") as f:
                    f.write(data)
        yield path


def ffprobe(path):
    """Packets per stream: (time in microseconds, size, key, crc)."""
    out = json.loads(run("ffprobe", "-v", "error", "-show_packets", "-show_streams", "-show_data_hash", "crc32",
                         "-of", "json", path))
    streams = {s["index"]: [] for s in out["streams"]}
    for p in out["packets"]:
        time = p.get("pts_time", p.get("dts_time"))
        if time is None:
            continue
        crc = p["data_hash"][-8:].lower()
        streams[p["stream_index"]].append((round(float(time) * 1e6), int(p["size"]), "K" in p["flags"], crc))
    return out["streams"], streams


def ours(program, path, seek=None):
    r = subprocess.run([program, path] + ([str(seek)] if seek is not None else []), stdout=subprocess.PIPE, text=True)
    tracks, info = {}, {}
    for line in r.stdout.splitlines():
        what, rest = line.split(" ", 1)
        if what == "packet":
            t, time, duration, key, size, crc = rest.split()
            tracks.setdefault(int(t), []).append((int(time), int(size), key == "1", crc))
        elif what == "track":
            tracks.setdefault(int(rest.split()[0]), [])
            info[int(rest.split()[0])] = rest
        else:
            info[what] = rest
    return info, tracks


def same(a, b):
    """Whether two packets agree; times may differ by the rounding of a millisecond."""
    return abs(a[0] - b[0]) <= 1000 and a[1:] == b[1:]


def check(program, path):
    problems = []
    streams, want = ffprobe(path)
    info, got = ours(program, path)
    if "error" in info:
        return ["error: " + info["error"]]
    if len(want) != len(got):
        problems.append(f"{len(got)} tracks, ffprobe has {len(want)}")
    for i, packets in want.items():
        mine = got.get(i, [])
        if streams[i]["codec_name"].startswith("pcm"):
            # sound frames are grouped differently: compare the amount
            if sum(p[1] for p in packets) != sum(p[1] for p in mine):
                problems.append(f"track {i}: {sum(p[1] for p in mine)} bytes, not {sum(p[1] for p in packets)}")
            continue
        if streams[i]["codec_name"] == "mov_text" and len(mine) == len(packets) + 1 and mine[-1][1] == 2:
            mine = mine[:-1]  # an empty subtitle that ends the track: ffprobe drops it, the edit list is over
        if len(packets) != len(mine):
            problems.append(f"track {i}: {len(mine)} packets, not {len(packets)}")
        for n, (a, b) in enumerate(zip(packets, mine)):
            if not same(a, b):
                problems.append(f"track {i} packet {n}: {b}, not {a}")
                break
    video = next((i for i, s in enumerate(streams) if s["codec_type"] == "video"), 0)
    if streams[video]["codec_name"].startswith("pcm"):
        return problems
    keys = [p[0] for p in got[video] if p[2]]
    end = max(p[0] for p in got[video])
    for target in [-1, 0, 1, 1_199_000, 2_500_000, end // 2, end, end + 9_000_000] + keys[:3]:
        expect = max((k for k in keys if k <= target), default=keys[0])
        info, after = ours(program, path, target)
        if int(info.get("seek", -9)) != expect:
            problems.append(f"seek {target}: {info.get('seek')} {info.get('error', '')}, not {expect}")
            continue
        tail = after[video]
        if not tail or tail != got[video][-len(tail):] or not tail[0][2] or tail[0][0] != expect:
            problems.append(f"seek {target}: wrong packets follow")
        # sound must not start after the key frame, or the first moments would be silent
        for i, s in enumerate(streams):
            if s["codec_type"] == "audio" and i != video and after[i] and after[i][0][0] > expect + 300_000:
                problems.append(f"seek {target}: sound starts {after[i][0][0] - expect} microseconds late")
    return problems


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--dir", help="keep the generated clips here")
    ap.add_argument("files", nargs="*")
    args = ap.parse_args()
    run("cargo", "build", "--release", "--example", "packets", "--manifest-path", os.path.join(CRATE, "Cargo.toml"))
    program = os.path.join(CRATE, "target", "release", "examples", "packets")
    with tempfile.TemporaryDirectory() as temp:
        folder = args.dir or temp
        os.makedirs(folder, exist_ok=True)
        failed = 0
        for path in args.files or make(folder):
            problems = check(program, path)
            failed += bool(problems)
            print("FAIL" if problems else "ok  ", os.path.basename(path))
            for p in problems:
                print("      " + p)
        print("all passed" if not failed else f"{failed} failed")
        sys.exit(bool(failed))


if __name__ == "__main__":
    main()
