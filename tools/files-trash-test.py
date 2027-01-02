#!/usr/bin/env python3
"""QEMU test of the Trash in Files (docs/ui/ui-guide.md, "Files"): moving to the Trash, the Trash view, its
actions and the dialogs that delete for good.

usage: tools/files-trash-test.py [build directory] [--shots <directory>]     (default: build-arm64)

Builds the image in <build directory> and boots it with a display, a keyboard and a tablet, without a
network. Files is driven by real input through the QMP socket; what happened is read from the disk over the
serial console. Every run is done as the desktop's own user: the first account, created on the first-start
screen, never root. The main run is done with the light theme and with the dark one; then, once each, the
user's own folders with `trash-clean` and a reboot, leaving and emptying the Trash in less common ways, a
trash folder of somebody else, and a full disk. Every run starts with a fresh disk. --shots
saves a PNG of the screen at every state the design shows. No host port is used.

The clicks assume the 800x600 screen and the place a first Files window gets."""
import json
import math
import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zlib

argv = sys.argv[1:]
shots = None
if "--shots" in argv:
    i = argv.index("--shots")
    shots = os.path.abspath(argv[i + 1])
    del argv[i:i + 2]
    os.makedirs(shots, exist_ok=True)
root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
build = os.path.join(root, argv[0] if argv else "build-arm64")
made = subprocess.run(["make", "-C", root, "BUILD=" + build], capture_output=True, text=True)
if made.returncode:
    print(made.stdout[-2000:] + made.stderr[-2000:])
    sys.exit("files-trash: cannot build the image")

SCREEN_W, SCREEN_H = 800, 600
# places in the first Files window
PATH_FIELD, SEARCH_FIELD = (300, 104), (410, 104)
RESTORE, EMPTY = (520, 104), (610, 104)
LIST_VIEW, ICON_VIEW = (441, 104), (467, 104)
SIDE_HOME, SIDE_TRASH = (73, 155), (73, 251)     # with Documents, Downloads and Pictures in the home folder
SIDE_TRASH_NO_PICTURES = (73, 227)
DOCK_FILES = (315, 580)                         # Files in the dock
EMPTY_SPACE = (400, 420)
SEARCH_IN_TRASH = (355, 104)
FIRST_TITLE = (100, 76)     # where the first window shows beside a second one


def row(i):
    return (300, 153 + 22 * i)


def cell(i):
    """Item i of the first line of the icon view."""
    return (218 + 80 * i, 150)


work = tempfile.mkdtemp(prefix="c3os-files-trash-")
failed = 0
qemu = qmp_file = None
out = bytearray()


def check(name, ok, detail=""):
    global failed
    print(("ok   " if ok else "FAIL ") + name + (("\n     " + detail.strip().replace("\n", "\n     ")) if not ok and detail else ""),
          flush=True)
    failed += 0 if ok else 1


USER, PASSWORD = "sen", "secret1"
HOME = "/home/" + USER


def boot(megabytes=64, theme="light", keep=False):
    global qemu, qmp_file, out
    out, qmp_file = bytearray(), None
    disk, qmp_path = os.path.join(work, "disk.img"), os.path.join(work, "qmp")
    if not keep:
        with open(disk, "wb") as f:
            f.truncate(megabytes << 20)
    if os.path.exists(qmp_path):
        os.remove(qmp_path)
    qemu = subprocess.Popen(
        ["qemu-system-aarch64", "-M", "virt,gic-version=2", "-cpu", "cortex-a57", "-smp", os.environ.get("C3_SMP") or "2", "-m", "128M",
         "-kernel", os.path.join(build, "c3os.elf"), "-device", "ramfb", "-device", "virtio-keyboard-device",
         "-device", "virtio-tablet-device", "-global", "virtio-mmio.force-legacy=false",
         "-drive", f"file={disk},if=none,format=raw,id=hd0", "-device", "virtio-blk-device,drive=hd0",
         "-nic", "none", "-device", "virtio-rng-device", "-qmp", f"unix:{qmp_path},server=on,wait=off",
         "-display", "none", "-serial", "stdio", "-monitor", "none"],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    proc, buf = qemu, out

    def reader():
        while True:
            data = proc.stdout.read1(4096)
            if not data:
                break
            buf.extend(data)

    threading.Thread(target=reader, daemon=True).start()
    end = time.time() + 60
    while b"login:" not in out and time.time() < end:
        time.sleep(0.1)
    run("root")
    time.sleep(3)       # the first-start screen, or the login screen
    if not keep:
        run(f"settings set ui.dark {int(theme == 'dark')}")
        type_(USER)
        key("tab")
        type_(PASSWORD)
        key("tab")
        type_(PASSWORD)
    else:
        type_(PASSWORD)
    key("ret")
    time.sleep(4)
    session = run("session")
    check("signed in on the screen", f"user {USER}" in session, session)


def run(cmd, seconds=30):
    """Type a command on the serial console and return what was printed up to the next prompt."""
    time.sleep(0.15)
    start = len(out)
    qemu.stdin.write((cmd + "\r").encode())
    qemu.stdin.flush()
    end = time.time() + seconds
    while time.time() < end:
        text = out[start:].decode(errors="replace")
        if "@meoos" in text and text.rstrip().endswith(("#", "$")):
            break
        time.sleep(0.05)
    return out[start:].decode(errors="replace").replace("\r", "")


def has(path):
    return "RC=0" in run(f"ls {path}; echo RC=$?")


def qmp(command, **arguments):
    global qmp_file
    if qmp_file is None:
        s = socket.socket(socket.AF_UNIX)
        s.connect(os.path.join(work, "qmp"))
        qmp_file = s.makefile("rw")
        qmp_file.readline()
        qmp("qmp_capabilities")
    qmp_file.write(json.dumps({"execute": command, "arguments": arguments}) + "\n")
    qmp_file.flush()
    while True:
        line = qmp_file.readline()
        if not line or '"return"' in line or '"error"' in line:
            return line


def real(event):
    qmp("input-send-event", events=event)
    time.sleep(0.1)


def click(at, button="left"):
    x, y = at
    real([{"type": "abs", "data": {"axis": "x", "value": math.ceil(x * 32768 / SCREEN_W)}},
          {"type": "abs", "data": {"axis": "y", "value": math.ceil(y * 32768 / SCREEN_H)}}])
    for down in (True, False):
        real([{"type": "btn", "data": {"down": down, "button": button}}])
    time.sleep(0.6)


def key(*codes):
    """Press the keys together, in this order."""
    for down, order in ((True, codes), (False, codes[::-1])):
        for code in order:
            real([{"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": code}}}])
    time.sleep(0.6)


def type_(text):
    for ch in text:
        code = {".": "dot", "-": "minus", " ": "spc", "/": "slash"}.get(ch, ch.lower())
        key("shift", code) if ch.isupper() else key(code)


def confirm():
    """Press the button that destroys: the focus starts on Cancel, so Tab first."""
    key("tab")
    key("ret")
    time.sleep(0.6)


def shot(name):
    if not shots:
        return
    ppm = os.path.join(work, "screen.ppm")
    qmp("screendump", filename=ppm)
    time.sleep(0.4)
    with open(ppm, "rb") as f:
        pixels = f.read()[-SCREEN_W * SCREEN_H * 3:]
    stride = SCREEN_W * 3
    raw = b"".join(b"\0" + pixels[y * stride:(y + 1) * stride] for y in range(SCREEN_H))

    def chunk(kind, body):
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))

    with open(os.path.join(shots, f"{theme}-{name}.png"), "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", SCREEN_W, SCREEN_H, 8, 2, 0, 0, 0))
                + chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b""))


def open_folder(path):
    click(SIDE_HOME)
    click(PATH_FIELD)
    key("ctrl", "a")
    type_(path)
    key("ret")


T = HOME + "/t"
TRASH = HOME + "/.trash/files"
INFO = HOME + "/.trash/info"


def as_user(*more):
    """Set the clock, then continue the serial console as the desktop's user and make the folders."""
    run('date -s "2026-12-24 13:02:00"')
    run("su " + USER)
    for folder in (HOME + "/Pictures", T) + more:
        run("mkdir " + folder)


def start_files():
    """Start Files from the dock, as its user would."""
    click(DOCK_FILES)
    time.sleep(2)


def test():
    as_user(T + "/Pictures-2025")
    # sorted as Files lists them: Pictures-2025, clip.wav, draft.txt, keep.txt, main.rs, report-old.md, setup.c3pkg
    for name in ("report-old.md", "draft.txt", "main.rs", "clip.wav", "setup.c3pkg", "keep.txt"):
        run(f"echo {name} > {T}/{name}")
    start_files()
    open_folder(T)

    click(row(2))
    key("delete")
    check("Del moves the file to the Trash without asking", not has(T + "/draft.txt") and has(TRASH + "/draft.txt"))
    info = run(f"cat {INFO}/draft.txt.trashinfo")
    check("with where it was", f"Path={T}/draft.txt" in info, info)

    click(row(2))       # keep.txt is where draft.txt was
    key("shift", "delete")
    key("ret")
    check("Shift+Del asks, and Enter does not delete", has(T + "/keep.txt"))
    key("shift", "delete")
    confirm()
    check("confirmed, it is deleted for good", not has(T + "/keep.txt") and not has(TRASH + "/keep.txt"))

    click(row(3), "right")
    shot("folder-menu")
    key("esc")
    click(SIDE_TRASH)
    run(f"rm {TRASH}/draft.txt {INFO}/draft.txt.trashinfo")
    click(SIDE_HOME)
    click(SIDE_TRASH)
    shot("trash-empty")
    key("ctrl", "n")
    key("ret")
    check("no New folder inside the Trash", "New folder" not in run(f"ls {HOME} {TRASH}"))

    open_folder(T)
    click(EMPTY_SPACE)
    key("ctrl", "a")
    key("delete")
    time.sleep(1)
    check("several items go one by one", all(has(f"{TRASH}/{n}") for n in ("Pictures-2025", "clip.wav", "main.rs", "setup.c3pkg")))
    for name, date in (("report-old.md", "24T12:40"), ("draft.txt", None), ("main.rs", "21T18:07"),
                       ("setup.c3pkg", "12T22:15"), ("clip.wav", "02T08:30")):
        if date:
            info = f"{INFO}/{name}.trashinfo"
            run(f"echo '[Trash Info]' > {info}; echo Path={T}/{name} >> {info}; echo DeletionDate=2026-12-{date}:00 >> {info}")

    click(SIDE_TRASH)
    # newest first: Pictures-2025, report-old.md, main.rs, setup.c3pkg, clip.wav
    click(row(1))
    shot("trash")
    click(row(1), "right")
    shot("trash-menu")
    key("esc")
    click(RESTORE)
    check("Restore puts the item back", has(T + "/report-old.md") and not has(TRASH + "/report-old.md"))

    click(row(1))       # main.rs
    key("delete")
    shot("delete-one")
    key("ret")
    check("Del in the Trash asks, and Enter does not delete", has(TRASH + "/main.rs"))
    key("shift", "delete")
    confirm()
    check("confirmed, the item is deleted", not has(TRASH + "/main.rs") and has(TRASH + "/clip.wav"))

    click(row(1))
    key("ctrl", "a")
    key("shift", "delete")
    shot("delete-many")
    key("esc")
    click(EMPTY)
    shot("empty-dialog")
    key("ret")
    check("Empty Trash asks, and Enter keeps everything", has(TRASH + "/clip.wav"))
    # the icon view: newest first, Pictures-2025, setup.c3pkg, clip.wav
    click(ICON_VIEW)
    click(cell(1))
    shot("trash-icons")
    click(RESTORE)
    check("icon view: Restore puts the selected item back", has(T + "/setup.c3pkg") and not has(TRASH + "/setup.c3pkg"))
    click(cell(0), "right")
    shot("trash-icons-menu")
    click((cell(0)[0] + 40, cell(0)[1] + 16))       # Restore, the first entry
    check("icon view: the right-click menu restores", has(T + "/Pictures-2025") and not has(TRASH + "/Pictures-2025"))
    click(LIST_VIEW)

    click(EMPTY)
    confirm()
    listing = run(f"ls {TRASH} {INFO}")
    check("confirmed, the Trash is empty", not any(n in listing for n in ("Pictures-2025", "clip.wav", "setup.c3pkg")), listing)

    # a drive without a Trash: something else stands where the folder would be
    run(f"rm -r {HOME}/.trash; echo x > {HOME}/.trash; echo c > {T}/clip.wav")
    open_folder(T)
    click(EMPTY_SPACE)
    type_("clip")       # selects clip.wav, whatever else is in the folder
    key("delete")
    shot("no-trash")
    key("ret")
    check("without a Trash it asks, and Enter keeps the file", has(T + "/clip.wav"))
    key("delete")
    confirm()
    check("confirmed, it is deleted for good", not has(T + "/clip.wav"))


def other_ways():
    as_user(T + "/sub")
    for name in ("one.txt", "two.txt", "three.txt"):
        run(f"echo {name} > {T}/{name}")
    start_files()
    open_folder(T)

    click(SIDE_TRASH)
    key("alt", "left")
    type_("one")
    key("delete")
    check("Alt+Left leaves the Trash", has(TRASH + "/one.txt"))
    click(SIDE_TRASH)
    key("backspace")
    type_("two")
    key("delete")
    check("Backspace leaves the Trash", has(TRASH + "/two.txt"))

    click(SIDE_TRASH)
    for chord in (("ctrl", "n"), ("ctrl", "shift", "n"), ("ctrl", "e"), ("f2",), ("ctrl", "i")):
        key(*chord)
    shot("trash-keys")
    check("the keys that make or rename do nothing in the Trash",
          "New folder" not in run(f"ls {HOME} {T} {TRASH}") and has(TRASH + "/one.txt"))
    click(SEARCH_IN_TRASH)
    type_("one")
    click(EMPTY)
    shot("empty-while-searching")
    confirm()
    check("Empty Trash takes also what a search hid", not has(TRASH + "/one.txt") and not has(TRASH + "/two.txt"))

    # an item that appears while the window is in the background
    info = f"{INFO}/late.txt.trashinfo"
    run(f"echo late > {TRASH}/late.txt; echo '[Trash Info]' > {info}; echo Path={HOME}/late.txt >> {info}")
    run(f"explorer {HOME}/Documents &")
    time.sleep(3)
    click(FIRST_TITLE)
    time.sleep(1)
    click(row(0))       # the only item: one.txt and two.txt were emptied
    click(RESTORE)
    check("the Trash is read again when the window gets the focus", has(HOME + "/late.txt"))

    # the folder ahead in the history has been moved to the Trash since it was open
    open_folder(T)
    click(EMPTY_SPACE)
    type_("sub")
    key("ret")
    key("alt", "left")
    time.sleep(1)       # the typed name is forgotten
    type_("sub")
    key("delete")
    check("a folder that was just open goes to the Trash", has(TRASH + "/sub"))
    key("alt", "right")
    shot("folder-gone")
    time.sleep(1)
    type_("three")
    key("delete")
    check("Forward to it stays in the folder that is left", has(TRASH + "/three.txt"))


def own_folders():
    """Documents, Desktop and Downloads; trash-clean as the user; and what is left after a reboot."""
    as_user()
    for folder in ("Documents", "Desktop", "Downloads"):
        run(f"echo {folder} > {HOME}/{folder}/in-{folder.lower()}.txt")
    start_files()
    for folder in ("Documents", "Desktop", "Downloads"):
        open_folder(f"{HOME}/{folder}")
        click(EMPTY_SPACE)
        key("ctrl", "a")
        key("delete")
        name = f"in-{folder.lower()}.txt"
        check(f"Del in {folder} moves to the user's Trash",
              has(f"{TRASH}/{name}") and not has(f"{HOME}/{folder}/{name}"))
    listing = run(f"ls -a -l {HOME}/.trash")
    entries = [line.split() for line in listing.splitlines() if line.startswith("d")]
    check("the trash folders belong to the user and are closed",
          len(entries) >= 3 and all(e[0] == "drwx------" and e[3] == USER for e in entries), listing)

    # one item is made old and two recent, so that 2027-03-01 tells them apart
    for folder, date in (("Desktop", "2027-01-01"), ("Documents", "2027-02-20"), ("Downloads", "2027-02-20")):
        name = f"in-{folder.lower()}.txt"
        info = f"{INFO}/{name}.trashinfo"
        run(f"echo '[Trash Info]' > {info}; echo Path={HOME}/{folder}/{name} >> {info}")
        run(f"echo DeletionDate={date}T00:00:00 >> {info}")
    run("exit")
    run('date -s "2027-03-01 12:00:00"')       # both dates are after the day the image was built: they are trusted
    run("su " + USER)
    text = run("trash-clean; echo RC=$?")
    check("trash-clean as the user removes what is older than 30 days",
          "RC=0" in text and not has(f"{TRASH}/in-desktop.txt"), text)
    check("and leaves the rest", has(f"{TRASH}/in-documents.txt") and has(f"{TRASH}/in-downloads.txt"))

    time.sleep(2)
    qemu.kill()
    qemu.wait()
    boot(keep=True)
    run("su " + USER)
    check("after a reboot the items are still there", has(f"{TRASH}/in-documents.txt"))
    start_files()
    click(SIDE_TRASH)
    shot("after-reboot")
    click(row(0))
    click(RESTORE)
    click(row(0))
    click(RESTORE)
    check("after a reboot Restore puts them back",
          has(f"{HOME}/Documents/in-documents.txt") and has(f"{HOME}/Downloads/in-downloads.txt"))


def foreign_folder():
    """A trash folder in the home folder that is not the user's."""
    run('date -s "2026-12-24 13:02:00"')
    run(f"mkdir {HOME}/.trash; chmod 700 {HOME}/.trash")      # made by root: not the user's
    run("su " + USER)
    run(f"echo mine > {HOME}/f.txt")
    start_files()
    click(SIDE_HOME)
    time.sleep(1)
    type_("f")
    key("delete")
    shot("user-no-trash")
    key("ret")
    check("with somebody else's trash folder it asks, and keeps the file", has(HOME + "/f.txt"))
    click(SIDE_TRASH_NO_PICTURES)
    shot("user-denied")


def full_disk():
    fill = HOME + "/fill"
    as_user(fill)
    a, b = HOME + "/a", HOME + "/b"
    run(f"echo victim > {T}/victim.txt")
    run(f"echo 0123456789012345678901234567890123456789 > {a}")
    for _ in range(11):
        run(f"cat {a} {a} > {b}; mv {b} {a}")
    n = 0
    for size in ("big", "small"):
        while n < 200 and "No space" not in run(f"cp {a} {fill}/{n}"):
            n += 1
        n += 1
        run(f"echo 0123456789012345678901234567890123456789 > {a}")
        for _ in range(4):
            run(f"cat {a} {a} > {b}; mv {b} {a}")
    usage = run("df")
    start_files()
    open_folder(T)
    type_("victim")
    key("delete")
    time.sleep(1)
    shot("disk-full")
    key("ret")
    check("full disk: the file stays", "victim" in run(f"cat {T}/victim.txt"), usage)
    check("full disk: nothing of it is in the Trash", not has(TRASH + "/victim.txt"))
    key("delete")
    confirm()
    check("full disk: confirmed, it is deleted for good", not has(T + "/victim.txt"), usage)


try:
    for theme, name, scenario, disk_mb in (("light", "light", test, 64), ("dark", "dark", test, 64),
                                           ("light", "own folders, trash-clean, reboot", own_folders, 64),
                                           ("light", "other ways", other_ways, 64),
                                           ("light", "somebody else's folder", foreign_folder, 64),
                                           ("light", "full disk", full_disk, 4)):
        print(f"-- {name}")
        boot(disk_mb, theme)
        scenario()
        text = out.decode(errors="replace")
        check("no crash", "EXCEPTION" not in text and "panic" not in text)
        qemu.kill()
        qemu.wait()
finally:
    if qemu:
        qemu.kill()
    shutil.rmtree(work, ignore_errors=True)
print("files-trash: all checks passed" if not failed else f"files-trash: {failed} FAILED")
sys.exit(1 if failed else 0)
