#!/usr/bin/env python3
"""Test of drag and drop in the running system (docs/graphics/gui.md, "Drag and drop"), with the test program
user/tests/dndtest.c: a files drag between two windows, a change of modifier without a move, Esc, a silent
window, the pointer's shape, the source or the target ending during a drag, private drags, a sandboxed app and a
program run by a path (names only, no peek), the files a sandboxed target may open and a sandboxed source may
offer, a question of the system in the way, a token that expired, injected input, the lock screen, and that
nothing keeps waking the display server.

usage: python3 tools/dnd-test.py [--dir DIR] BUILD

The test runs as a signed-in user "tester".

BUILD is a test image (`make SOC=qemu-virt TEST_IMAGE=1 BUILD=<dir>`: it has dndtest, `gtest inj` and
`sandbox install`). The machine's disk lies in DIR and is removed at the end."""
import argparse
import os
import re
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tests"))
from c3test.vm import Vm  # noqa: E402

failed = []


def check(name, ok, detail=""):
    print(("ok   " if ok else "FAIL ") + name + ("" if ok or not detail else f"\n     {detail}"), flush=True)
    if not ok:
        failed.append(name)


class Side:
    """One window of dndtest."""

    def __init__(self, vm, name, x, y, color, options="", program="dndtest"):
        self.vm, self.name = vm, name
        mark = vm.mark()
        self.win = vm.launch(f"{program} {name} {x} {y} {color} {options}", title=name, timeout=30)
        vm.expect(rf"dnd {name} ready id=\d+", 10, mark=mark)
        self.start = vm.since(mark).replace("\r", "")
        time.sleep(0.5)                                     # the open animation

    def centre(self):
        w = next(w for w in self.vm.windows() if w.id == self.win.id)
        return w.x + w.w // 2, w.y + w.top + w.h // 2

    def kill(self):
        self.vm.sh(f"kill {self.win.pid}")
        time.sleep(0.5)


def lines(vm, mark, name):
    time.sleep(0.6)
    return [m for m in re.findall(rf"dnd {name} ([^\r\n]*)", vm.since(mark))]


def has(got, pattern):
    return any(re.match(pattern, line) for line in got)


def pointer(vm, x, y):
    """The pixels of the pointer at x, y (the test machine draws it in software); the plate starts further out."""
    vm.move(x - 4, y)
    vm.move(x, y)
    time.sleep(0.6)                                         # past the motion of a new shape
    return vm.screendump().crop_bytes(x - 3, y - 2, 16, 19)


def pointer_shapes(vm):
    """The arrow wherever a release would drop, "not allowed" everywhere else."""
    a = Side(vm, "SrcA", 20, 60, "993333", "files=/tmp/a.txt")
    targets = [(Side(vm, name, x, y, color, options), name, drops) for name, x, y, color, options, drops in (
        ("Mover", 260, 60, "339933", "accept=move", True),
        ("Copier", 520, 60, "333399", "accept=copy", True),
        ("Refuses", 260, 240, "666633", "accept=none", False),
        ("Silent", 520, 240, "336666", "", False))]
    spots = [(side.centre(), name, drops) for side, name, drops in targets] + [((700, 480), "no window", False)]
    arrows = [pointer(vm, *spot) for spot, _, _ in spots]   # without a drag: the arrow on the same background
    mark = pick(vm, a)
    for (spot, name, drops), arrow in zip(spots, arrows):
        check(f"pointer, {name}: {'arrow' if drops else 'not allowed'}", (pointer(vm, *spot) == arrow) == drops)
    vm.key("esc")
    drop(vm)
    check("pointer: the drag ended", has(lines(vm, mark, "SrcA"), "END op=0"), lines(vm, mark, "SrcA"))
    for side in [a] + [t[0] for t in targets]:
        side.kill()


def pick(vm, side):
    """Press in the source window; the program starts its drag."""
    mark = vm.mark()
    vm.move(*side.centre())
    vm.button(True)
    vm.expect(rf"dnd {side.name} begin r=-?\d+", 10, mark=mark)
    return mark


def over(vm, side):
    x, y = side.centre()
    vm.move(x - 4, y)
    vm.move(x, y)
    time.sleep(0.4)


def drop(vm):
    vm.button(False)
    time.sleep(0.8)


def modifier(vm, down):
    vm.qmp_cmd("input-send-event", events=[{"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": "ctrl"}}}])
    time.sleep(0.3)


def wakeups(vm):
    """Wake-ups of the display server in five idle seconds."""
    time.sleep(3)
    vm.out("guiperf reset")
    time.sleep(5)
    return int(re.search(r"wakeups=(\d+)", vm.out("guiperf")).group(1))


def files_drag(vm):
    a = Side(vm, "SrcA", 20, 60, "993333", "files=/tmp/a.txt,/tmp/b.txt bad")
    b = Side(vm, "TgtB", 260, 60, "339933", "accept=copy peek")
    c = Side(vm, "Silent", 520, 60, "333399")
    check("without a drag or a press every call is refused",
          "idle answer=-1 take=-1 open=-1 peek=-1 begin=-1" in a.start, a.start)

    mark = pick(vm, a)
    got = lines(vm, mark, "SrcA")
    check("bad descriptions are refused", has(got, r"bad r=-1 -1 -1 -1 -1 -1$"), got)
    check("the drag starts and the press ends for the source", has(got, "begin r=0") and has(got, "up"), got)
    over(vm, b)
    got = lines(vm, mark, "TgtB")
    check("the window under the pointer is told, without names", has(got, r"DRAG .* m=00 kind=1 ops=3 n=2"), got)
    check("a system program may peek", has(got, r"peek n=22 \[/tmp/a.txt;/tmp/b.txt;\]"), got)
    check("and answer", has(got, "answer r=0"), got)
    vm.screendump("dnd-plate")

    before = vm.mark()
    modifier(vm, True)
    got = lines(vm, before, "TgtB")
    check("a modifier alone sends a new position", has(got, r"DRAG .* m=02 "), got)
    modifier(vm, False)

    drop(vm)
    got = lines(vm, mark, "TgtB")
    check("the drop", has(got, r"DROP .* m=00 kind=1 op=2 n=2"), got)
    check("too small a buffer keeps the token", has(got, "size=22"), got)
    check("then the full paths", has(got, r"take n=22 \[/tmp/a.txt;/tmp/b.txt;\]"), got)
    check("once only", has(got, "again r=-1"), got)
    check("the source hears how it ended", has(lines(vm, mark, "SrcA"), "END op=2 m=00"), lines(vm, mark, "SrcA"))

    mark = pick(vm, a)
    over(vm, b)
    vm.key("esc")
    drop(vm)
    got_a, got_b = lines(vm, mark, "SrcA"), lines(vm, mark, "TgtB")
    check("Esc cancels: leave, end with nothing, no drop",
          has(got_b, "LEAVE") and not has(got_b, "DROP") and has(got_a, "END op=0"), (got_a, got_b))

    mark = pick(vm, a)
    over(vm, c)
    drop(vm)
    got_a, got_c = lines(vm, mark, "SrcA"), lines(vm, mark, "Silent")
    check("a window that does not answer refuses",
          has(got_c, "DRAG") and has(got_c, "LEAVE") and not has(got_c, "DROP") and has(got_a, "END op=0"), (got_a, got_c))

    mark = pick(vm, a)
    over(vm, b)
    a.kill()
    got = lines(vm, mark, "TgtB")
    check("the source ends during a drag: the target is told it left", has(got, "LEAVE"), got)
    drop(vm)
    check("and nothing is dropped", not has(lines(vm, mark, "TgtB"), "DROP"), lines(vm, mark, "TgtB"))

    a = Side(vm, "SrcA", 20, 60, "993333", "files=/tmp/a.txt")
    d = Side(vm, "Dies", 520, 200, "666633", "accept=move exit=drop")
    mark = pick(vm, a)
    over(vm, d)
    drop(vm)
    check("a target that ends before taking", has(lines(vm, mark, "SrcA"), "END op=1"), lines(vm, mark, "SrcA"))

    d = Side(vm, "Dies", 520, 200, "666633", "accept=move")
    mark = pick(vm, a)
    over(vm, d)
    d.kill()
    drop(vm)
    check("a target killed during a drag: nothing takes it", has(lines(vm, mark, "SrcA"), "END op=0"),
          lines(vm, mark, "SrcA"))

    mark = pick(vm, a)
    over(vm, b)
    drop(vm)
    check("and the next drag works", has(lines(vm, mark, "SrcA"), "END op=2"), lines(vm, mark, "SrcA"))
    for side in (a, b, c):
        side.kill()


def raise_on_drop(vm):
    """The window that takes a drop comes to the front with the keyboard; a refused drop changes nothing."""
    a = Side(vm, "SrcA", 20, 60, "993333", "files=/tmp/a.txt")
    b = Side(vm, "TgtB", 260, 60, "339933", "accept=copy")
    c = Side(vm, "Refuses", 520, 60, "666633", "accept=none")

    def front():
        top = max(vm.windows(), key=lambda w: w.z)
        return top.id, top.focus

    for target, after, what in ((c, a, "a refused drop leaves the source in front"),
                                (b, b, "an accepted drop brings the target to the front, with the keyboard")):
        mark = pick(vm, a)
        over(vm, target)
        drop(vm)
        check(what, has(lines(vm, mark, "SrcA"), "END") and front() == (after.win.id, True),
              f"{front()}, wanted {after.win.id}")
    for side in (a, b, c):
        side.kill()


def private_drag(vm):
    a = Side(vm, "Priv", 20, 60, "993333", "private=hello accept=move")
    b = Side(vm, "Other", 260, 60, "339933", "accept=copy")
    mark = pick(vm, a)
    over(vm, b)
    got_a, got_b = lines(vm, mark, "Priv"), lines(vm, mark, "Other")
    check("a private drag stays with its window, also outside it",
          any(re.match(r"DRAG x=(\d+) .*kind=2", line) and int(re.match(r"DRAG x=(\d+)", line).group(1)) > 160
              for line in got_a) and not has(got_b, "DRAG"), (got_a, got_b))
    drop(vm)
    got = lines(vm, mark, "Priv")
    check("and is dropped on itself", has(got, r"DROP .* kind=2 op=1") and has(got, r"take n=6 \[hello;\]") and
          has(got, "END op=1"), got)
    check("the other window got nothing", not lines(vm, mark, "Other"), lines(vm, mark, "Other"))
    a.kill()
    b.kill()


def outsiders(vm):
    """An installed app and a program run by its path."""
    vm.out("cp /data/apps/dndbox/app.elf /tmp/dndcopy")
    a = Side(vm, "SrcA", 20, 60, "993333", "files=/tmp/a.txt,/tmp/b.txt")
    for program, name in (("dndbox", "Boxed"), ("/tmp/dndcopy", "Copied")):
        b = Side(vm, name, 260, 60, "339933", "accept=copy peek open", program=program)
        mark = pick(vm, a)
        over(vm, b)
        got = lines(vm, mark, name)
        check(f"{name}: told of the drag without a name", has(got, "DRAG") and not any("a.txt" in line for line in got), got)
        check(f"{name}: may not peek", has(got, "peek r=-1"), got)
        drop(vm)
        got = lines(vm, mark, name)
        for i, (file, text) in enumerate((("a.txt", "alpha"), ("b.txt", "beta"))):
            check(f"{name}: a read-only descriptor of dropped item {i}, once, with no path",
                  has(got, rf"open i={i} ok data=\[{text}\] size={len(text) + 1} write=-1 chmod=-1 again=-1 "
                           rf"map=\[{re.escape(file)}\]$"), got)
        check(f"{name}: gets the names only", has(got, r"take n=12 \[a.txt;b.txt;\]"), got)
        b.kill()
    a.kill()

    a = Side(vm, "BoxSrc", 20, 60, "993333", "files=/etc/passwd", program="dndbox")
    mark = pick(vm, a)
    check("an installed app cannot offer a closed place", has(lines(vm, mark, "BoxSrc"), "begin r=-1"), lines(vm, mark, "BoxSrc"))
    vm.button(False)
    a.kill()
    a = Side(vm, "BoxPriv", 20, 60, "993333", "private=x accept=move", program="dndbox")
    mark = pick(vm, a)
    drop(vm)
    got = lines(vm, mark, "BoxPriv")
    check("but a private drag works", has(got, "begin r=0") and has(got, r"take n=2 \[x;\]"), got)
    a.kill()


HOME = "/home/tester"
OWN = HOME + "/.appdata/dndbox/own.txt"
DOC = HOME + "/Documents/doc.txt"


def offered(vm, files, target="accept=copy open", program="dndtest", ops=""):
    """A files drag from a new source onto a new target. Returns what both said."""
    a = Side(vm, "Src", 20, 60, "993333", f"files={files} {ops}", program=program)
    b = Side(vm, "Box2", 260, 60, "339933", target, program="dndbox2")
    mark = pick(vm, a)
    over(vm, b)
    drop(vm)
    got = lines(vm, mark, "Src"), lines(vm, mark, "Box2")
    a.kill()
    b.kill()
    return got


def refused(got, count):
    return all(has(got, rf"open i={i} r=-1$") for i in range(count))


def closed_places(vm):
    """What a system program offers and a sandboxed app must not get."""
    for what, files in (("/etc and the programs", ["/etc/passwd", "/data/apps/dndbox/app.elf"]),
                        ("hidden entries and the trash", [HOME + "/.hidden/f", HOME + "/.trash/f"]),
                        ("another app's data", [HOME + "/.appdata/other/f"]),
                        ("what is no regular file", ["/tmp", "/dev/null", "/proc/meminfo"]),
                        ("a file that is not there, a path with '..'", ["/tmp/none", "/tmp/../tmp/a.txt"])):
        _, got = offered(vm, ",".join(files))
        check(f"a sandboxed target gets no descriptor of {what}", refused(got, len(files)), got)


def boxed_source(vm):
    """What an installed app may offer."""
    src, got = offered(vm, OWN, target="accept=copy open", program="dndbox")
    check("an installed app may offer a file of its own folder", has(src, "begin r=0"), src)
    check("but another app does not get it", refused(got, 1) and has(got, r"take n=8 \[own.txt;\]"), got)
    a = Side(vm, "Src", 20, 60, "993333", f"files={OWN}", program="dndbox")
    b = Side(vm, "TgtB", 260, 60, "339933", "accept=move")
    mark = pick(vm, a)
    over(vm, b)
    drop(vm)
    got = lines(vm, mark, "TgtB")
    check("a system program gets its path", has(got, rf"take n={len(OWN) + 1} \[{OWN}"), got)   # the source's line may cut in
    a.kill()
    b.kill()
    for what, files in (("a file it may not read", DOC), ("a file only others gave it", "/tmp/a.txt"),
                        ("a folder", HOME + "/.appdata/dndbox"), ("a path with '..'", HOME + "/.appdata/dndbox/../dndbox/own.txt"),
                        ("one good file and one bad", OWN + ",/etc/passwd")):
        src, _ = offered(vm, files, program="dndbox")
        check(f"an installed app cannot offer {what}", has(src, "begin r=-1"), src)


def granted_source(vm):
    """The Documents folder granted to the source, and taken away again between the drop and the open."""
    vm.send("exit\r")
    vm.out("sandbox allow dndbox documents tester")
    vm.send("su tester\r")
    vm.expect(r"tester@meoos:[^\n]*\$ ", 10, what="tester's shell")
    src, got = offered(vm, DOC, program="dndbox")
    check("with the Documents folder granted, the app offers a file of it", has(src, "begin r=0"), src)
    check("and another app gets its descriptor", has(got, r"open i=0 ok data=\[note\] "), got)

    a = Side(vm, "Src", 20, 60, "993333", f"files={DOC}", program="dndbox")
    b = Side(vm, "Box2", 260, 60, "339933", "accept=copy open wait=5000", program="dndbox2")
    mark = pick(vm, a)
    over(vm, b)
    drop(vm)
    vm.send("exit\r")
    vm.out("sandbox deny dndbox documents tester")
    vm.send("su tester\r")
    time.sleep(5)
    got = lines(vm, mark, "Box2")
    check("the right is asked again at the open: taken away, no descriptor", refused(got, 1), got)
    a.kill()
    b.kill()


def question(vm, seconds, app):
    """An installed app that makes the system ask a permission question after `seconds`. An app is asked once:
    each use takes another copy."""
    return Side(vm, "Asker", 520, 260, "666633", f"ask={seconds * 1000}", program=app)


def in_the_way(vm):
    """A question of the system, during a drag and after a drop; a token that is used too late."""
    a = Side(vm, "Src", 20, 60, "993333", "files=/tmp/a.txt")
    b = Side(vm, "Box2", 260, 60, "339933", "accept=copy open", program="dndbox2")
    ask = question(vm, 4, "dndask")
    mark = pick(vm, a)
    over(vm, b)
    time.sleep(5)
    vm.screendump("dnd-question")
    drop(vm)
    got_a, got_b = lines(vm, mark, "Src"), lines(vm, mark, "Box2")
    check("a permission question ends a drag: nothing is dropped",
          has(got_b, "LEAVE") and not has(got_b, "DROP") and has(got_a, "END op=0"), (got_a, got_b))
    vm.key("tab")                                           # to Deny: no key answers the question by itself
    vm.key("ret")
    time.sleep(1)
    ask.kill()
    b.kill()

    b = Side(vm, "Box2", 260, 60, "339933", "accept=copy open wait=6000", program="dndbox2")
    ask = question(vm, 4, "dndask2")
    mark = pick(vm, a)
    over(vm, b)
    drop(vm)
    time.sleep(7)
    got = lines(vm, mark, "Box2")
    check("with a question up, a drop gives no descriptor", has(got, "DROP") and refused(got, 1), got)
    vm.key("tab")                                           # to Deny: no key answers the question by itself
    vm.key("ret")
    time.sleep(1)
    ask.kill()
    b.kill()

    b = Side(vm, "Box2", 260, 60, "339933", "accept=copy open wait=11000", program="dndbox2")
    mark = pick(vm, a)
    over(vm, b)
    drop(vm)
    time.sleep(12)
    got = lines(vm, mark, "Box2")
    check("an expired token opens nothing", refused(got, 1) and has(got, "take r=-1"), got)
    a.kill()
    b.kill()


def injected(vm):
    a = Side(vm, "SrcA", 20, 60, "993333", "files=/tmp/a.txt")
    b = Side(vm, "TgtB", 260, 60, "339933", "accept=copy")
    box = Side(vm, "Boxed", 520, 60, "333399", "accept=copy", program="dndbox")
    for target, name, allowed in ((b, "TgtB", True), (box, "Boxed", False)):
        mark = vm.mark()
        vm.out("gtest inj ptr %d %d" % a.centre())
        vm.out("gtest inj btn 1 1")
        vm.expect(r"dnd SrcA begin r=0", 10, mark=mark)
        x, y = target.centre()
        vm.out(f"gtest inj ptr {x} {y}")
        time.sleep(0.3)
        vm.out("gtest inj btn 1 0")
        got, got_a = lines(vm, mark, name), lines(vm, mark, "SrcA")
        if allowed:
            check("injected input can drop on a system program, and it is marked",
                  has(got, r"DROP .* m=80 ") and has(got_a, "END op=2 m=80"), (got, got_a))
        else:
            check("but not on an installed app",
                  not has(got, "DRAG") and not has(got, "DROP") and has(got_a, "END op=0"), (got, got_a))
    for side in (a, b, box):
        side.kill()


def locked(vm):
    a = Side(vm, "SrcA", 20, 60, "993333", "files=/tmp/a.txt")
    b = Side(vm, "TgtB", 260, 60, "339933", "accept=copy")
    mark = pick(vm, a)
    over(vm, b)
    vm.out("session lock")
    time.sleep(0.5)
    got_a, got_b = lines(vm, mark, "SrcA"), lines(vm, mark, "TgtB")
    check("the lock cancels a drag", has(got_b, "LEAVE") and has(got_a, "END op=0"), (got_a, got_b))
    drop(vm)
    check("and nothing is dropped", not has(lines(vm, mark, "TgtB"), "DROP"))


def run(vm):
    vm.need_hooks()
    vm.out("sandbox install dndtest dndbox DndBox")           # installed (sandboxed) copies, while still root
    vm.out("sandbox install dndtest dndbox2 DndBox2")
    vm.out("sandbox install dndtest dndask DndAsk")
    vm.out("sandbox install dndtest dndask2 DndAskTwo")
    # The test image is signed in as "tester"; only that user's programs may inject input
    check("the screen is signed in", "active, user tester" in vm.out("session"))
    mark = vm.mark()
    vm.send("su tester\r")
    vm.expect(r"tester@meoos:[^\n]*\$ ", 10, mark=mark, what="tester's shell")
    for folder in (".hidden", ".trash", ".appdata", ".appdata/other", ".appdata/dndbox"):
        vm.sh(f"mkdir {HOME}/{folder}")                      # some are there already
    for path, text in (("/tmp/a.txt", "alpha"), ("/tmp/b.txt", "beta"), (DOC, "note"), (OWN, "mine"),
                       (HOME + "/.hidden/f", "h"), (HOME + "/.trash/f", "t"), (HOME + "/.appdata/other/f", "o")):
        vm.out(f"echo {text} > {path}")
    idle = wakeups(vm)
    files_drag(vm)
    pointer_shapes(vm)
    raise_on_drop(vm)
    private_drag(vm)
    outsiders(vm)
    closed_places(vm)
    boxed_source(vm)
    granted_source(vm)
    in_the_way(vm)
    injected(vm)
    after = wakeups(vm)
    check("an idle system wakes the display server no more often than before", after <= idle + 3, f"{idle} {after}")
    locked(vm)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--dir", help="where the disk and the screenshots go (default: a temporary folder)")
    parser.add_argument("build")
    args = parser.parse_args()
    out = Path(args.dir or tempfile.mkdtemp(prefix="dnd-test-"))
    out.mkdir(parents=True, exist_ok=True)
    vm = Vm(str(out), kernel=str(Path(args.build) / "c3os.elf"), name="dnd")
    vm.disk_mb = 256
    try:
        vm.boot(fresh_disk=True, timeout=90)
        run(vm)
    finally:
        vm.stop()
        vm.cleanup()
        for disk in out.glob("dnd*.img"):
            os.unlink(disk)
    print(f"dnd-test: {len(failed)} failed")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
