#!/usr/bin/env python3
"""Makes the song collection of the Music app's design boards, to compare screenshots and to try the app.

usage: tools/music-fixture.py <folder>        (needs ffmpeg)

Writes <folder>/Music (silent FLAC files with tags and the design's lengths, and two playlists), <folder>/state
(the favourites and the session: "Lantern Street" at 1:24 of the playlist "Morning run") and <folder>/load.sh,
the commands that fetch all of it into a running MeoOS from an HTTP server of this folder at 10.0.2.2 (run the
server with: python3 -m http.server <port> --bind 127.0.0.1 --directory <folder>). The port is $PORT, 55010 by
default."""
import os
import subprocess
import sys
import urllib.parse

# artist, album, year, then the songs as "title length"
ALBUMS = [
    ("Mai Harbour", "Paper Boats", 2024, ["Paper Boats 3:35", "Folded Corners 2:48"]),
    ("Mai Harbour", "Long Way Home", 2022, ["Long Way Home 3:24"]),
    ("The Lanterns", "Night Market", 2025, ["Market Opens 3:08", "Lantern Street 3:52", "Steam and Neon 4:15",
                                            "Umbrella Row 2:57", "Two Plastic Stools 3:33", "Last Bowl 4:41",
                                            "Shutters Down 5:02"]),
    ("Orbit Kiosk", "Soft Machines", 2023, ["Pilot Light 4:03", "Orbit 5:12"]),
    ("Orbit Kiosk", "Static Garden", 2021, ["Ninth Floor 2:59"]),
    ("Hollow Pine", "Rain on Tin", 2023, ["Moss 4:27", "Rain on Tin 5:26"]),
    ("Low Tide Trio", "Low Tide", 2020, ["Low Tide 6:04", "Slack Water 7:18"]),
    ("Low Tide Trio", "Harbour Lights", 2019, ["Harbour Lights 4:10"]),
    ("Nora Vale", "Small Hours", 2024, ["Loose Change 3:19", "Night Bus 3:40"]),
    ("Field Notes", "Kites", 2018, ["Red Kite 2:41"]),
]
PLAYLISTS = {
    "Morning run": ["Red Kite", "Lantern Street", "Pilot Light", "Night Bus", "Folded Corners", "Orbit", "Steam and Neon"],
    "Late work": ["Slack Water", "Moss", "Low Tide"],
}
FAVOURITES = ["Lantern Street", "Last Bowl"]
HOME = "/root"


def records(kind, rows):
    lines = [f"senos-music-{kind} 1"] + ["\t".join(str(f) for f in row) for row in rows] + [f"\\end\t{len(rows)}"]
    return "\n".join(lines) + "\n"


def write(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    out = sys.argv[1]
    port = int(os.environ.get("PORT", "55010"))
    songs = {}                                          # title -> (path below Music, seconds, artist)
    for artist, album, year, titles in ALBUMS:
        for number, entry in enumerate(titles, 1):
            title, length = entry.rsplit(" ", 1)
            minutes, seconds = length.split(":")
            seconds = int(minutes) * 60 + int(seconds)
            path = f"{artist}/{album}/{number:02} {title}.flac"
            songs[title] = (path, seconds, artist)
            target = os.path.join(out, "Music", path)
            os.makedirs(os.path.dirname(target), exist_ok=True)
            tags = {"title": title, "artist": artist, "album": album, "track": number, "date": year}
            command = ["ffmpeg", "-hide_banner", "-loglevel", "error", "-y", "-f", "lavfi", "-i",
                       "anullsrc=r=44100:cl=mono", "-t", str(seconds), "-c:a", "flac", "-sample_fmt", "s16"]
            for key, value in tags.items():
                command += ["-metadata", f"{key}={value}"]
            subprocess.run(command + [target], check=True)
    for name, titles in PLAYLISTS.items():
        lines = ["#EXTM3U"]
        for title in titles:
            path, seconds, artist = songs[title]
            lines += [f"#EXTINF:{seconds},{artist} - {title}", f"../{path}"]
        write(os.path.join(out, "Music", "Playlists", f"{name}.m3u8"), "\n".join(lines) + "\n")
    where = lambda title: f"{HOME}/Music/{songs[title][0]}"
    history = [(where(t), 1, 3, 1_790_000_000 + i) for i, t in enumerate(FAVOURITES)]
    write(os.path.join(out, "state", "history"), records("history", sorted(history)))
    queue = [(where(t), i, int(t == "Lantern Street")) for i, t in enumerate(PLAYLISTS["Morning run"])]
    write(os.path.join(out, "state", "session"), records("session", [(84000, 70, 0, 0)] + queue))

    commands, folders = [], set()
    for root, _, files in sorted(os.walk(out)):
        for name in sorted(files):
            source = os.path.relpath(os.path.join(root, name), out)
            if source == "load.sh":
                continue
            if source.startswith("state" + os.sep):
                target = f"{HOME}/.appdata/music/{name}"
            else:
                target = f"{HOME}/{source}"
            parts = os.path.dirname(target).split("/")
            for n in range(3, len(parts) + 1):
                folder = "/".join(parts[:n])
                if folder not in folders:
                    folders.add(folder)
                    commands.append(f'mkdir "{folder}"')
            url = f"http://10.0.2.2:{port}/{urllib.parse.quote(source)}"
            commands.append(f'wget "{url}" -O "{target}"')
    write(os.path.join(out, "load.sh"), "\n".join(commands) + "\n")
    print(f"{len(songs)} songs in {out}")


if __name__ == "__main__":
    main()
