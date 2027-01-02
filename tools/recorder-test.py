#!/usr/bin/env python3
"""Voice Recorder's window in the running system (docs/system/audio-design.md, "Voice Recorder").

usage: tools/recorder-test.py BUILD      (BUILD: an amd64 image made with
       `make SOC=qemu-pc AUDIO=1 TESTS=1 TEST=1 BUILD=<dir>`)

The machine has a virtio-sound device. The app records the kernel's test tone (sound.input.device = test), so
nothing depends on a microphone, and what it plays goes into a WAV file in BUILD/recorder-test. Checked: record,
pause, recording while minimised and with the screen locked, stop, play, rename, delete, and that closing the
window keeps the recording."""
import array
import os
import re
import sys
import time
import wave
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tests"))
os.environ["ARCH"] = "amd64"
os.environ.setdefault("C3_SMP", "4")
from c3test.vm import Vm, load_arch  # noqa: E402

FOLDER = "/root/Recordings"
BYTES_PER_SECOND = 96000
PASSWORD = "unlock-me"
failed = []


def check(name, ok, detail=""):
    print(("ok   " if ok else "FAIL ") + name + ("" if ok or not detail else f"\n     {detail}"), flush=True)
    if not ok:
        failed.append(name)


def files(vm):
    """{name: size} of the recordings."""
    text = vm.out(f"ls -l {FOLDER}", 60)
    return {m.group(2).strip(): int(m.group(1)) for m in re.finditer(r"\s(\d+) +((?:Recording|Lecture)[^\r\n]*\.wav)", text)}


def shown(vm, w):
    return [t.s for t in vm.texts() if t.pid == w.pid]


def place_ms(vm, w):
    """The two times under the picture: where playing is, and the length."""
    return [int(m.group(1)) * 60 + int(m.group(2)) for m in (re.fullmatch(r"(\d+):(\d\d)", s) for s in shown(vm, w)) if m]


def run(vm):
    vm.out("settings set sound.input.device test", 60)
    w = vm.launch("recorder", title="Voice Recorder", timeout=90)
    vm.wait_text("0 recordings", w, timeout=30)

    vm.key("spc")
    vm.wait_text("Stop", w, timeout=30)
    time.sleep(3)
    check("the top bar shows the microphone in use", "recorder(" in vm.out("cat /proc/audio", 30))
    vm.click_text("Pause", w, timeout=30)
    time.sleep(1)
    held = files(vm)
    time.sleep(3)
    check("nothing is written while paused", files(vm) == held, f"{held} then {files(vm)}")
    vm.click_text("Resume", w, timeout=30)

    vm.click(*vm.window(pid=w.pid).minimize)
    before = sum(files(vm).values())
    time.sleep(4)
    after = sum(files(vm).values())
    check("it records while minimised", after - before > 2 * BYTES_PER_SECOND, f"{before} then {after} bytes")
    chip = re.findall(r"chip id=\d+ at=(\d+),(\d+) windows=\d+ app=recorder", Path(vm.log_path).read_text(errors="replace"))
    vm.click(int(chip[-1][0]), int(chip[-1][1]))
    time.sleep(1)

    # only a password gets past the lock screen again
    mark = vm.mark()
    vm.send("passwd %s\r" % vm.desktop_user)
    for prompt in ("New password: ", "Retype new password: "):
        vm.expect(prompt, 40, mark=mark, what="passwd's prompt")
        mark = vm.mark()
        vm.send(PASSWORD + "\r")
    vm.expect("updated successfully", 40, mark=mark)
    vm.sh("session lock", ok=True)
    before = sum(files(vm).values())
    time.sleep(4)
    after = sum(files(vm).values())
    check("it records with the screen locked", after - before > 2 * BYTES_PER_SECOND, f"{before} then {after} bytes")
    vm.type(PASSWORD)
    vm.key("ret")
    time.sleep(3)

    vm.key("esc")
    vm.wait_text("1 recording", w, timeout=30)
    first = files(vm)
    check("one recording is saved", len(first) == 1 and all(n.startswith("Recording ") for n in first), str(first))

    vm.click_text("Play", w, timeout=30)
    time.sleep(2)
    early = place_ms(vm, w)
    time.sleep(2)
    later = place_ms(vm, w)
    check("playing moves the position", max(later[-2:-1] or [0]) > 0 and later != early, f"{early} then {later}")
    vm.key("esc")
    time.sleep(1)

    vm.key("f2")
    time.sleep(1)
    for _ in range(40):
        vm.key("backspace")
    vm.type("Lecture")
    vm.key("ret")
    vm.wait_text("Lecture", w, timeout=30)
    check("renamed", list(files(vm)) == ["Lecture.wav"], str(files(vm)))

    vm.key("delete")
    time.sleep(1.5)
    vm.key("ret")
    time.sleep(1.5)
    check("Enter on the delete question cancels", "Lecture.wav" in files(vm), str(files(vm)))
    vm.key("delete")
    vm.click_text("Delete", timeout=30)
    vm.wait_text("0 recordings", w, timeout=30)
    check("deleted", files(vm) == {}, str(files(vm)))

    vm.key("spc")
    vm.wait_text("Stop", w, timeout=30)
    time.sleep(3)
    vm.close_window(w, timeout=30)
    saved = files(vm)
    time.sleep(2)
    check("closing the window ends and keeps the recording",
          len(saved) == 1 and files(vm) == saved and min(saved.values()) > BYTES_PER_SECOND, f"{saved} then {files(vm)}")


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    build = Path(sys.argv[1])
    out = build / "recorder-test"
    out.mkdir(parents=True, exist_ok=True)
    played = out / "played.wav"
    vm = Vm(str(out), kernel=str(build / load_arch().KERNEL), name="recorder")
    vm.disk_mb = 128
    vm.extra_args = ["-audiodev", f"wav,id=a0,path={played},out.frequency=48000,out.channels=2,out.format=s16",
                     "-device", "virtio-sound-pci,audiodev=a0"]
    try:
        vm.boot(fresh_disk=True, timeout=300)
        run(vm)
    finally:
        vm.stop()
    with wave.open(str(played)) as f:
        peak = max(array.array("h", f.readframes(f.getnframes())), default=0)
    check("the recording was heard", peak > 500, f"peak {peak}")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
