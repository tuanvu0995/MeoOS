#!/usr/bin/env python3
"""Test of the sound control in the running system (docs/system/audio-design.md, "The sound control"): the speaker on the
bar, its popup, and the Sound page of System Settings, that all of them, `volume` and /proc/audio stay in step while
open, and that the volume is 30 on a new disk and that the last one set is kept over a restart. QEMU writes the sound to a file: nothing is heard.

usage: python3 tools/sound-ui-test.py [--shots DIR] [--song FILE] BUILD

BUILD is an image made with `make AUDIO=1 TEST=1 GUI_W=1280 GUI_H=800 BUILD=<dir>` (the PC: SOC=qemu-pc, and ARCH=amd64
in the environment). --song is a sound file for the Music app (with it the popup is shown with a song); --shots keeps
screenshots, light and dark.
"""
import argparse
import http.server
import re
import shutil
import sys
import tempfile
import threading
import time
from functools import partial
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tests"))
from c3test.vm import Vm, load_arch  # noqa: E402

POPUP_W, BAR, CELL = 272, 24, 24
failed = []


def check(name, ok, detail=""):
    print(("ok   " if ok else "FAIL ") + name + ("" if ok or not detail else f"\n     {detail}"), flush=True)
    if not ok:
        failed.append(name)


def setting(vm, key):
    return vm.out(f"settings get {key}").strip().split()[-1]


def gain(vm):
    """The left output gain the mixer applies (Q15), from /proc/audio."""
    return int(re.search(r"^gain left (\d+) ", vm.out("cat /proc/audio"), re.M).group(1))


def gain_of(percent):
    return percent * percent * 32768 // 10000       # mix_volume_q15()


def look(vm, box):
    """The pixels of a part of the screen, after it had time to follow a change. The pointer is moved away first: at
    the speaker it would lie over the parts compared."""
    vm.move(400, 500)
    time.sleep(1.2)
    return vm.screendump().crop_bytes(*box)


def bar_and_popup(vm):
    """A change made elsewhere reaches the speaker on the bar and the open popup."""
    left, (x, _) = popup(vm)
    cell, row = (x - CELL // 2, 0, CELL, BAR), (left + 1, BAR + 4, POPUP_W - 2, 28)
    seen = {}
    for name, command in (("30", "volume 30"), ("80", "volume 80"), ("0", "volume 0"), ("muted", "volume mute")):
        vm.out(command)
        seen[name] = (look(vm, cell), look(vm, row))
    for i, what in enumerate(("the speaker on the bar", "the open popup")):
        check(f"{what} follows `volume`", len({v[i] for v in seen.values()}) == 4)
    vm.out("volume unmute")
    vm.out("volume 80")
    check("... and returns to the same picture", (look(vm, cell), look(vm, row)) == seen["80"])
    close(vm)


def page_in_step(vm, window, speaker):
    """The open Sound page follows changes made elsewhere, and the rest follows the page."""
    def shows(percent):
        time.sleep(1.2)
        return vm.has_text(f"{percent}%", window)

    vm.out("volume 45")
    check("the open Sound page follows `volume`", shows(45))
    vm.key("volumeup")
    check("... and the volume key", shows(50))
    vm.scroll(*speaker, -1)
    check("... and the wheel over the speaker", shows(45))
    switch = vm.find_text("Mute", window)
    row = (window.x, switch.y - 4, window.w, switch.h + 8)
    on = look(vm, row)
    vm.key("audiomute")
    muted_row = look(vm, row)
    check("... and the mute key", muted_row != on and gain(vm) == 0)
    cell = (speaker[0] - CELL // 2, 0, CELL, BAR)
    muted_cell = look(vm, cell)
    value = vm.find_text("45%", window)
    vm.click(value.center[0] - 40, value.center[1])     # on the track, left of the figure
    time.sleep(0.8)
    chosen = int(setting(vm, "sound.output.volume"))
    check("a click on the page's slider sets the volume and ends the mute",
          chosen != 45 and setting(vm, "sound.output.mute") in ("0", "false"), f"{chosen}")
    check("... which the page, the bar, `volume` and the mixer show",
          shows(chosen) and look(vm, cell) != muted_cell and vm.out("volume").strip().endswith(f"volume {chosen}")
          and gain(vm) == gain_of(chosen), vm.out("cat /proc/audio"))


def machine(build, out, sound):
    arch = load_arch()
    vm = Vm(str(out), kernel=str(Path(build) / arch.KERNEL), name="ui" if sound else "ui-mute")
    vm.disk_mb = 256
    vm.extra_args = list(arch.NET_ARGS)
    if sound:
        vm.extra_args += ["-audiodev", f"wav,id=a0,path={out}/ui.wav",
                          *(["-device", "ich9-intel-hda", "-device", "hda-duplex,audiodev=a0"] if arch.NAME == "amd64"
                            else ["-device", "virtio-sound-device,audiodev=a0"])]
    vm.start(fresh_disk=True)
    vm.wait_boot(90)
    time.sleep(3)       # the display server's message comes after the prompt
    vm.login()
    return vm


def popup(vm):
    """Open the popup; (left edge, speaker's middle)."""
    x, y = vm.wininfo()[1]["snd"]
    if vm.wininfo()[1]["popup"] == 0:
        vm.click(x, y)
        time.sleep(0.8)
    return x + CELL // 2 - POPUP_W, (x, y)


def close(vm):
    vm.key("esc")
    time.sleep(0.5)


def shot(vm, shots, name):
    vm.move(400, 500)
    time.sleep(0.8)
    image = vm.screendump(name)
    if shots:
        shutil.copy(Path(vm.outdir) / f"{name}.png", shots / f"{name}.png")
    return image


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("build")
    parser.add_argument("--shots", type=Path)
    parser.add_argument("--song", type=Path)
    parser.add_argument("--title", default="Morning Walk", help="the title the song's tags give")
    args = parser.parse_args()
    out = Path(tempfile.mkdtemp(prefix="sound-ui-"))
    if args.shots:
        args.shots.mkdir(parents=True, exist_ok=True)
    vm = machine(args.build, out, sound=True)
    try:
        check("a new disk plays at volume 30", vm.out("volume").strip().endswith("volume 30"), vm.out("volume"))
        check("... which the mixer applies", gain(vm) == gain_of(30), vm.out("cat /proc/audio"))
        left, _ = popup(vm)
        row = (left + 1, BAR + 4, POPUP_W - 2, 28)
        first = look(vm, row)
        shot(vm, args.shots, "popup-new-disk")
        close(vm)
        vm.out("volume 60")
        vm.out("volume 30")
        popup(vm)
        check("... and the popup shows", look(vm, row) == first)
        close(vm)
        bar_and_popup(vm)
        vm.out("volume 60")
        time.sleep(1)
        left, speaker = popup(vm)
        check("a click on the speaker opens the popup", vm.wininfo()[1]["popup"] != 0)
        volume_row = BAR + 4 + 14
        vm.click(left + 9 + 8, volume_row)
        time.sleep(0.5)
        check("the popup's speaker button mutes", setting(vm, "sound.output.mute") in ("1", "true"))
        vm.click(left + 9 + 8, volume_row)
        time.sleep(0.5)
        check("and unmutes", setting(vm, "sound.output.mute") in ("0", "false"))
        vm.click(left + 33 + 48, volume_row)    # a quarter of the 194 px track
        time.sleep(0.5)
        check("a click on the slider sets the volume", 22 <= int(setting(vm, "sound.output.volume")) <= 28,
              setting(vm, "sound.output.volume"))
        vm.drag(left + 33 + 48, volume_row, left + 33 + 145, volume_row)
        time.sleep(0.5)
        check("a drag moves it", 72 <= int(setting(vm, "sound.output.volume")) <= 78, setting(vm, "sound.output.volume"))
        close(vm)
        before = int(setting(vm, "sound.output.volume"))
        vm.scroll(*speaker, 2)
        time.sleep(0.5)
        check("the wheel over the speaker turns up", int(setting(vm, "sound.output.volume")) == before + 10,
              setting(vm, "sound.output.volume"))
        vm.scroll(*speaker, -1)
        time.sleep(0.5)
        check("and down", int(setting(vm, "sound.output.volume")) == before + 5)
        vm.key("volumedown")
        time.sleep(0.5)
        check("the volume key turns down", int(setting(vm, "sound.output.volume")) == before,
              setting(vm, "sound.output.volume"))
        state = vm.out("cat /proc/audio")
        check("/proc/audio names the output in use", " current" in state, state)
        # the first output row: under the volume row, the line and the "Output" caption
        left, _ = popup(vm)
        vm.click(left + 60, BAR + 4 + 28 + 9 + 20 + 12)
        time.sleep(1)
        check("a click on an output chooses it", setting(vm, "sound.output.device") == "speakers",
              setting(vm, "sound.output.device"))
        level = int(setting(vm, "sound.output.volume"))
        check("... at the same volume", gain(vm) == gain_of(level), f"{level}: {gain(vm)}")
        close(vm)
        for dark in (0, 1):
            theme = "dark" if dark else "light"
            vm.out(f"settings set ui.dark {dark}")
            time.sleep(1)
            popup(vm)
            shot(vm, args.shots, f"popup-{theme}")
            close(vm)
        # the bar's speaker with the popup closed: at 30 % (one wave) and muted
        for name, command in (("bar-30", "volume 30"), ("bar-muted", "settings set sound.output.mute 1")):
            vm.out(command)
            for dark in (0, 1):
                vm.out(f"settings set ui.dark {dark}")
                time.sleep(1)
                shot(vm, args.shots, f"{name}-{'dark' if dark else 'light'}")
        vm.out("settings set sound.output.mute 0")
        vm.out("volume 60")
        vm.out("settings set ui.dark 0")
        left, _ = popup(vm)
        height = 4 + 28 + 9 + 20 + 24 + 9 + 24
        vm.click(left + 60, BAR + height - 12)
        window = vm.wait_window("System Settings", timeout=30)
        time.sleep(2)
        check("Sound settings... opens System Settings on Sound", vm.has_text("Test sound", window))
        for dark in (0, 1):
            vm.out(f"settings set ui.dark {dark}")
            time.sleep(1.5)
            shot(vm, args.shots, f"settings-{'dark' if dark else 'light'}")
        vm.out("settings set ui.dark 0")
        time.sleep(1.5)
        check("the Sound page shows the volume", vm.has_text("60%", window))
        page_in_step(vm, window, speaker)
        vm.close_window(window)
        # the last choice, made on the bar, is what the next start uses: the machine is stopped without a shutdown,
        # so only what the system saved by itself is on the disk
        left, _ = popup(vm)
        vm.click(left + 33 + 48, volume_row)
        time.sleep(0.5)
        vm.click(left + 9 + 8, volume_row)
        close(vm)
        chosen = setting(vm, "sound.output.volume")
        cell = (speaker[0] - CELL // 2, 0, CELL, BAR)
        popup(vm)
        row = (left + 1, BAR + 4, POPUP_W - 2, 28)
        before_stop = (look(vm, cell), look(vm, row))
        close(vm)
        time.sleep(2)
        vm.start(fresh_disk=False)
        vm.wait_boot(90)
        time.sleep(3)
        vm.login()
        check("the volume is kept over a restart", chosen != "30" and setting(vm, "sound.output.volume") == chosen,
              f"{chosen} -> {setting(vm, 'sound.output.volume')}")
        check("... and the mute", setting(vm, "sound.output.mute") in ("1", "true"))
        check("... which the mixer applies", gain(vm) == 0)
        popup(vm)
        check("... and the bar and the popup show", (look(vm, cell), look(vm, row)) == before_stop)
        close(vm)
        vm.out("settings set sound.output.mute 0")
        vm.out("volume 60")
        if args.song:
            server = http.server.ThreadingHTTPServer(("127.0.0.1", 0),
                                                     partial(http.server.SimpleHTTPRequestHandler,
                                                             directory=str(args.song.parent)))
            threading.Thread(target=server.serve_forever, daemon=True).start()
            for _ in range(30):
                if "10.0.2." in vm.out("ifconfig"):
                    break
                time.sleep(1)
            # as the desktop's user, whose popup shows it: the serial shell is root and may be another account
            home = "/root" if vm.desktop_user == "root" else f"/home/{vm.desktop_user}"
            vm.out(f"mkdir -p {home}/Music")
            vm.out(f"wget http://{vm.arch.HOST_ADDR}:{server.server_address[1]}/{args.song.name} "
                   f"-O {home}/Music/{args.song.name}", timeout=120)
            vm.out(f"chown -R {vm.desktop_user} {home}/Music")
            vm.click(*vm.wininfo()[1]["start"])       # the Start menu starts it as that user
            time.sleep(1)
            vm.type("music")
            vm.key("ret")
            music = vm.wait_window("Music", timeout=90)
            vm.click_text("Songs", music, timeout=60)
            vm.click_text(args.title, music, timeout=60, double=True)
            time.sleep(4)
            for dark in (0, 1):
                vm.out(f"settings set ui.dark {dark}")
                time.sleep(1)
                popup(vm)
                shot(vm, args.shots, f"popup-song-{'dark' if dark else 'light'}")
                close(vm)
            vm.close_window(music)
    finally:
        vm.cleanup()
    vm = machine(args.build, out, sound=False)
    try:
        time.sleep(2)
        for dark in (0, 1):
            vm.out(f"settings set ui.dark {dark}")
            time.sleep(1)
            popup(vm)
            shot(vm, args.shots, f"popup-none-{'dark' if dark else 'light'}")
            close(vm)
    finally:
        vm.cleanup()
    shutil.rmtree(out, ignore_errors=True)
    print(f"\n{len(failed)} failed" + (f": {', '.join(failed)}" if failed else ""))
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
