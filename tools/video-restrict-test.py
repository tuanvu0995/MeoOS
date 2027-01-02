#!/usr/bin/env python3
"""Test of the Video app's two processes in the running system (docs/apps/video.md, "Reading strangers' files"): what a
restricted player cannot do, what the front part does for it, and what happens when it is killed.

usage: python3 tools/video-restrict-test.py [--dir DIR] BUILD

BUILD and the QEMU settings are those of tools/video-sound-test.py, whose clips and helpers this uses. Run that test
too: it covers playing with sound.

The test "idle" (a playing film holds off the idle lock) runs only when asked for with --only, because its BUILD needs
the hooks of tools/session-test.py, which make a "minute" of the lock short:

    make SOC=qemu-virt AUDIO=1 TEST=1 TESTS=1 EXTRA_SRCS=tools/session-test-hooks.c \
        SOC_LDFLAGS=-Wl,--wrap=user_secrets_remove,--wrap=svc_session_start,--wrap=svc_session_end BUILD=<dir>
"""
import argparse
import importlib.util
import os
import re
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
spec = importlib.util.spec_from_file_location("sound_test", ROOT / "tools/video-sound-test.py")
sound = importlib.util.module_from_spec(spec)
spec.loader.exec_module(sound)
check, note = sound.check, sound.note


def videos(vm):
    """The pids of the video processes."""
    return sorted(pid for pid, state, name in vm.ps() if name == "video")


def wait(what, condition, seconds=15.0):
    end = time.time() + seconds
    while time.time() < end:
        value = condition()
        if value:
            return value
        time.sleep(0.3)
    raise AssertionError(f"timed out: {what}")


def titles(vm):
    return [w.title for w in vm.windows()]


def pick(vm, name):
    """A file in the system's Open window, which starts in the folder of the film."""
    wait("the Open window", lambda: "Open" in titles(vm))
    time.sleep(0.8)  # it takes no click right after it opens
    vm.click_text(name, double=True, timeout=10)


def play(vm, path):
    return vm.launch(f"video /{path}", title=path.rsplit("/", 1)[-1], timeout=30)


def closed(vm):
    """No Open window and none under it."""
    wait("the Open window closes", lambda: not {"Open", "Video"} & set(titles(vm)))


def close(vm, title):
    """Close a film that was started without --stats."""
    vm.close_window(vm.window(title=title))
    wait("both processes end", lambda: not videos(vm))


def refused(vm):
    check("after the rights are gone a player opens no file, window, clipboard or process",
          "could still do: 0x0" in vm.out("video --check-restriction /vp9-opus.webm", 30))


def processes(vm):
    window = sound.start(vm, "vp9-opus.webm")
    pids = videos(vm)
    check("a film is shown by two processes", len(pids) == 2 and window.pid == max(pids), f"{pids} {window.pid}")
    for pid in pids:
        line = next((l for l in vm.out("ps").splitlines() if l.split()[:1] == [str(pid)]), "")
        note(f"{'player' if pid == window.pid else 'front'}: {line.strip()}")
    # /proc/procs: PID SERIAL UID THREADS RUNTIME_MS RSS_KB PRIVATE_KB ...
    for line in vm.out("cat /proc/procs").splitlines():
        fields = line.split()
        if fields[:1] and fields[0].isdigit() and int(fields[0]) in pids:
            who = "player" if int(fields[0]) == window.pid else "front"
            note(f"{who}: {fields[5]} kB resident, {fields[6]} kB of its own")
    sound.stop(vm, window)
    wait("both processes end", lambda: not videos(vm))
    check("closing the window ends both", True)


def killed(vm):
    window = sound.start(vm, "vp9-opus.webm")
    time.sleep(1)
    vm.out(f"kill {window.pid}")
    wait("the front part ends", lambda: not videos(vm))
    check("a killed player: the front part ends too, and nothing is left", not titles(vm), titles(vm))


def open_another(vm):
    first = play(vm, "v/vp9-opus.webm")
    time.sleep(1)
    vm.key("ctrl", "o")
    pick(vm, "av1-opus.webm")
    wait("the other film", lambda: titles(vm) == ["av1-opus.webm"])
    wait("one player", lambda: len(videos(vm)) == 2)
    check("Ctrl+O starts a new player and ends the old one", first.pid not in videos(vm))
    # a file that cannot be played leaves the film that is shown
    time.sleep(1)
    vm.key("ctrl", "o")
    wait("the Open window", lambda: "Open" in titles(vm))
    time.sleep(0.8)
    check("the Open window for a film lists videos only", not vm.has_text("nfd.srt"))
    pick(vm, "broken.webm")
    wait("the dialog", lambda: "Video" in titles(vm) and "Open" not in titles(vm))
    time.sleep(1.5)
    vm.screendump("restrict-refused")
    vm.key("ret")
    closed(vm)
    check("a file that is no film: a dialog, and the old film stays", titles(vm) == ["av1-opus.webm"], titles(vm))
    # and so does giving up
    time.sleep(1)
    vm.key("ctrl", "o")
    wait("the Open window", lambda: "Open" in titles(vm))
    time.sleep(0.8)
    vm.key("esc")
    closed(vm)
    check("Esc in the Open window leaves the film", titles(vm) == ["av1-opus.webm"], titles(vm))
    close(vm, "av1")


def open_from_files(vm):
    """What Files does with a double click is `win_launch`; the test hook `winlaunch` makes the same call."""
    vm.launch("winlaunch 'video /vp9-opus.webm'", title="vp9", timeout=30)
    time.sleep(1)
    vm.sh("winlaunch 'video /av1-opus.webm'")
    wait("the second film", lambda: sorted(titles(vm)) == ["av1-opus.webm", "vp9-opus.webm"])
    wait("two pairs of processes", lambda: len(videos(vm)) == 4)
    check("a second file opened while a film plays gets a player of its own", True)
    # the fronts too: a player killed before its film is ready makes its front show the failure dialog
    sound.kill_videos(vm)
    wait("all ended", lambda: not videos(vm) and not titles(vm))
    # two launches at once: the second arrives while the first is still starting
    vm.sh("winlaunch 'video /vp9-opus.webm' 'video /av1-opus.webm'")
    wait("both films", lambda: sorted(titles(vm)) == ["av1-opus.webm", "vp9-opus.webm"])
    wait("two pairs of processes", lambda: len(videos(vm)) == 4)
    check("a file opened while the first is just starting is not lost", True)


def empty(vm):
    # without a film the Open window starts in the user's documents
    vm.out("mkdir -p /root/Documents && cp /vp9-opus.webm /root/Documents/")
    vm.sh("video &")
    wait("the empty window", lambda: "Video" in titles(vm))
    time.sleep(1)
    vm.key("ctrl", "o")
    pick(vm, "vp9-opus.webm")
    wait("the film", lambda: titles(vm) == ["vp9-opus.webm"])
    check("the empty window opens a film", True)
    vm.close_window(vm.window(title="vp9"))
    wait("both processes end", lambda: not videos(vm))


def bad_files(vm):
    for name, label in (("nfd.srt", "not a film"), ("h264.mp4", "no decoder")):
        vm.sh(f"video /{name} &")
        wait("the dialog", lambda: "Video" in titles(vm) or "Software" in titles(vm))
        if "Software" in titles(vm):    # amd64: the offer to install the codec add-on; closing it is "not installed"
            vm.close_window(vm.window(title="Software"))
            wait("the dialog", lambda: "Video" in titles(vm))
        time.sleep(0.8)
        vm.screendump(f"restrict-{name.split('.')[0]}")
        vm.key("ret")
        wait("the app ends", lambda: not videos(vm) and not titles(vm))
        check(f"{label}: a dialog, then nothing is left", True)


def subtitles(vm):
    window = play(vm, "v/vp9-opus.webm")
    time.sleep(1)
    vm.key("spc")
    time.sleep(0.5)
    # the subtitles button is the last but one of the bar (before full screen); "Open file..." is the last row of its menu
    bottom = window.y + window.top + window.h
    bar = bottom - 14

    def open_file():
        vm.click(window.x + window.w - 46, bar)
        time.sleep(0.8)
        vm.click(window.x + window.w - 100, bottom - 28 - 16)

    open_file()
    wait("the Open window", lambda: "Open" in titles(vm))
    time.sleep(0.8)
    check("the Open window for subtitles lists subtitle files only", not vm.has_text("vp9-opus.webm", exact=True,
                                                                                win=vm.window(title="Open")))
    pick(vm, "nfd.srt")
    closed(vm)
    time.sleep(1)
    vm.screendump("restrict-subtitles")
    vm.click(window.x + window.w - 46, bar)
    time.sleep(0.8)
    vm.screendump("restrict-subtitles-menu")
    vm.key("esc")
    check("a subtitle file is added through the front part", videos(vm) != [])
    open_file()
    pick(vm, "empty.srt")
    wait("the dialog", lambda: "Video" in titles(vm) and "Open" not in titles(vm))
    time.sleep(1)
    vm.screendump("restrict-no-subtitles")
    vm.key("ret")
    closed(vm)
    check("a file without subtitles: a dialog, and the film stays", titles(vm) == ["vp9-opus.webm"], titles(vm))
    close(vm, "vp9")


def window_frame(vm, wav):
    """The user's own changes of the window after the rights are gone."""
    window = sound.start(vm, "flash.webm")
    time.sleep(1)
    before = (window.w, window.h)
    vm.click(*window.maximize)
    large = wait("maximised", lambda: (w := vm.window(pid=window.pid)) and w.maximized and w)
    time.sleep(1)
    vm.screendump("restrict-maximized")
    check("the window is maximised", (large.w, large.h) != before, f"{before} {large}")
    vm.click(*large.maximize)
    wait("restored", lambda: (w := vm.window(pid=window.pid)) and not w.maximized)
    w = vm.window(pid=window.pid)
    corner = (w.x + w.w + 1, w.y + w.top + w.h + 1)
    vm.drag(*corner, corner[0] + 100, corner[1] + 70, steps=10)
    time.sleep(1)
    sized = vm.window(pid=window.pid)
    check("the window is resized by its corner", sized.w > w.w and sized.h > w.h, f"{w} {sized}")
    vm.screendump("restrict-resized")
    vm.click(*sized.minimize)
    time.sleep(1)
    wav.read()
    time.sleep(3)
    check("minimised: the sound goes on", sound.level_at(wav.read(), 1000) > 1000)
    vm.screendump("restrict-minimized")
    vm.out(f"kill {window.pid}")
    wait("ended", lambda: not videos(vm))


def idle(vm):
    def locks():
        """Whether the screen locks by itself within three times the limit; it is unlocked again then."""
        end = time.time() + 18
        while time.time() < end:
            if "locked" in vm.out("session"):
                time.sleep(1)
                vm.type(password)
                vm.key("ret")
                wait("unlocked", lambda: "active" in vm.out("session"))
                time.sleep(1)
                return True
            time.sleep(0.5)
        return False

    def stays():
        time.sleep(14)  # more than twice the limit, without input
        return "active" in vm.out("session")

    # the desktop's account needs a password to be unlocked with
    password = "video-pass"
    mark = vm.mark()
    vm.send(f"passwd {vm.desktop_user}\n")
    for prompt in ("New password: ", "Retype new password: "):
        vm.expect(prompt, mark=mark)
        mark = vm.mark()
        vm.send(password + "\n")
    vm.expect("updated successfully", 40, mark=mark)

    vm.out("sessiontest idleunit 2000")
    vm.out("settings set session.idle_lock_min 3")  # 6 s
    try:
        window = sound.start(vm, "flash.webm")
        check("idle: a playing film keeps the screen unlocked", stays())
        vm.key("spc")
        check("idle: a paused film lets it lock", locks())
        vm.key("spc")
        time.sleep(1)
        vm.click(*vm.window(pid=window.pid).minimize)
        check("idle: a playing film in a minimised window lets it lock", locks())
        vm.click(*dict(vm.wininfo()[1]["chips"])[window.id])
        wait("restored", lambda: not vm.window(pid=window.pid).minimized)
        check("idle: restored, the film holds the lock off again", stays())
        vm.key("ctrl", "o")
        wait("the Open window", lambda: "Open" in titles(vm))
        check("idle: the Open window pauses the film, and the screen locks", locks())
        vm.key("esc")
        closed(vm)
        sound.stop(vm, window)
        wait("both processes end", lambda: not videos(vm))
        window = sound.start(vm, "vp9-opus.webm")  # 6 s long
        check("idle: after the end of the film it locks", locks())
        sound.stop(vm, window)
    finally:
        vm.out("settings set session.idle_lock_min 0")


def start_time(vm):
    times = []
    for _ in range(5):
        began = time.time()
        vm.send("video /vp9-opus.webm &\r")
        picture = None
        while time.time() - began < 15:
            shot = vm.screendump()
            # testsrc2 has a saturated red bar at its left, which nothing on the desktop has
            if any(shot.px(x, y)[:3] == (255, 0, 0) or (shot.px(x, y)[0] > 240 and max(shot.px(x, y)[1:3]) < 20)
                   for x in range(100, 420, 8) for y in (200, 260, 320, 380)):
                picture = time.time() - began
                break
        times.append(picture)
        vm.close_all_windows()
        wait("ended", lambda: not videos(vm))
    note(f"from the command to the first picture: {[None if t is None else round(t * 1000) for t in times]} ms; "
         f"load of this computer {os.getloadavg()[0]:.0f}")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("build")
    parser.add_argument("--dir", type=Path, help="keep clips, logs and pictures here")
    parser.add_argument("--only", help="run only these tests")
    args = parser.parse_args()
    out = args.dir or Path(args.build) / "video-restrict-test"
    clips = out / "clips"
    clips.mkdir(parents=True, exist_ok=True)
    sound.make_clips(clips)
    h264 = clips / "h264.mp4"
    if not h264.exists():
        h264.write_bytes((ROOT / "rust/c3container/tests/data/plain.mp4").read_bytes())
    server = sound.serve(clips)
    vm, wav = sound.machine(args.build, out, sound=True)
    tests = {"refused": refused, "processes": processes, "killed": killed, "open": open_another, "from-files": open_from_files, "empty": empty,
             "bad": bad_files, "subtitles": subtitles, "window": lambda vm: window_frame(vm, wav),
             "idle": idle, "start": start_time}
    try:
        sound.fetch(vm, server.server_address[1], [*sound.CLIPS, "flash.webm", "nfd.srt", "h264.mp4"])
        # a folder short enough that the Open window shows all of it
        vm.out("mkdir -p /v && cp /vp9-opus.webm /av1-opus.webm /nfd.srt /v/")
        vm.out("cp /nfd.srt /v/broken.webm && echo hello > /v/empty.srt")
        # "start" measures and checks nothing, "idle" needs a build of its own: they run only when asked for
        for name in args.only.split(",") if args.only else [n for n in tests if n not in ("idle", "start")]:
            try:
                tests[name](vm)
            except Exception as e:  # one broken test does not stop the others
                check(name, False, str(e)[-1200:])
                vm.screendump(f"failed-{name}")
            sound.kill_videos(vm)
            vm.close_all_windows()
        state = vm.out("ps")
        check("no ended process is left uncollected", not re.search(r"\sZ\s.*video", state), state)
    finally:
        vm.cleanup()
    print(f"\n{len(sound.failed)} failed" + (f": {', '.join(sound.failed)}" if sound.failed else ""))
    sys.exit(1 if sound.failed else 0)


if __name__ == "__main__":
    main()
