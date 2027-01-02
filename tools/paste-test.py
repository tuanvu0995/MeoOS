#!/usr/bin/env python3
"""Test of pasting by the user's own action in the running system (docs/security/sandbox-design.md, "Paste"), with the test
program user/tests/pastetest.c installed as a sandboxed app: asking whether there is text shows no question; reading
on the app's own is refused; Ctrl+V, Shift+Insert, a pick in the clipboard history and the menu's "Paste" from the
real keyboard give the content once, also after the user denied the "clipboard" permission; a dimmed "Paste", clicks
in the app's own window, a read that comes late and injected input get nothing; and a dialog of the system or the lock
screen ends a paste at once, also when it is gone again before the read.

usage: python3 tools/paste-test.py [--dir DIR] BUILD

BUILD is a test image (`make TEST_IMAGE=1 BUILD=<dir>` with the SOC of ARCH: it has pastetest, `gtest inj` and
`sandbox install`). The machine's disk lies in DIR and is removed at the end."""
import argparse
import os
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tests"))
from c3test.vm import Vm, load_arch  # noqa: E402

LEADER = "meta_l"
PASSWORD = "pppppp"                                     # as short as passwd takes it
failed = []


def check(name, ok, detail=""):
    print(("ok   " if ok else "FAIL ") + name + ("" if ok or not detail else f"\n     {detail}"), flush=True)
    if not ok:
        failed.append(name)


def answer(vm, name, act, want):
    """Do something and compare the line the program then prints."""
    mark = vm.mark()
    act()
    try:
        got = vm.expect(r"paste (?!ready)[^\r\n]*", 10, mark=mark, what=name).group(0)
    except Exception as e:  # noqa: BLE001  (a missing line is one failed check, not the end of the test)
        got = str(e)
    check(name, got == want, got)


def typed(vm, char):
    return lambda: vm.key(char)


def injected_paste(vm):
    for code, down in ((29, 1), (47, 1), (47, 0), (29, 0)):      # Ctrl down, V down, V up, Ctrl up
        vm.out(f"gtest inj key {code} {down}")


def run(vm):
    vm.need_hooks()
    vm.out("sandbox install pastetest pastebox PasteBox")
    check("the screen is signed in", "active, user tester" in vm.out("session"))
    vm.send("su tester\r")                             # only that user's programs may inject input
    time.sleep(1)
    vm.launch("pastebox", title="PasteTest", timeout=30)
    time.sleep(0.8)

    refused = "size=-1 get=-1"
    pasted, nothing = 'size=5 get=5 [hello] again=-1', "size=-1 get=-1 [] again=-1"
    answer(vm, "the app may copy", typed(vm, "c"), "paste set r=0")
    answer(vm, "whether there is text needs no answer from anybody", typed(vm, "h"), "paste has r=1")
    check("and no question was asked", len(vm.windows()) == 1, vm.windows())
    vm.send("exit\r")                                  # the answer is stored as root
    time.sleep(1)
    vm.out("sandbox deny pastebox clipboard tester")
    answer(vm, "reading on its own is refused", typed(vm, "b"), f"paste background {refused}")
    answer(vm, "Ctrl+V gives the content once, also after Deny", lambda: vm.key("ctrl", "v"), f"paste key {pasted}")
    answer(vm, "and nothing is left of it", typed(vm, "b"), f"paste background {refused}")

    answer(vm, "Ctrl+Shift+V is a paste too", lambda: vm.key("ctrl", "shift", "v"), f"paste key {pasted}")

    vm.key("w")
    answer(vm, "a focus change ends the paste", lambda: vm.key("ctrl", "v"), f"paste key {nothing}")
    vm.key("x")
    answer(vm, "so does a new clipboard content", lambda: vm.key("ctrl", "v"), f"paste key {nothing}")
    vm.key("c")
    time.sleep(0.5)

    vm.key("l")
    answer(vm, "a read that comes late gets nothing", lambda: vm.key("ctrl", "v"), f"paste key {nothing}")

    def from_menu():
        vm.key("f10")                                   # the File menu, its first item chosen
        time.sleep(0.5)
        vm.key("ret")

    answer(vm, "the menu's Paste, whatever the app called it", from_menu, f"paste menu {pasted}")

    def changed_while_open():
        vm.key("m")
        time.sleep(0.3)
        vm.key("f10")
        time.sleep(2)
        vm.key("ret")                                   # for the app, if the menu closed: else it would paste
        vm.key("b")

    answer(vm, "a menu that changes while open closes", changed_while_open, f"paste background {refused}")

    def from_history():
        vm.key(LEADER, "shift", "v")
        time.sleep(0.8)
        vm.key("ret")

    answer(vm, "a pick in the clipboard history", from_history, f"paste history {pasted}")

    answer(vm, "Shift+Insert is a paste too", lambda: vm.key("shift", "insert"), f"paste insert {pasted}")

    def own_menu():
        w = vm.window(title="PasteTest")
        x, y = w.x + w.w // 2, w.y + w.top + w.h // 2
        vm.click(x, y, button="right")                  # where an app would open its own menu
        vm.click(x, y)                                  # and the choice in it

    answer(vm, "a click in the app's own window is no paste", own_menu, f"paste click {nothing}")

    mark = vm.mark()
    vm.key("d")
    vm.expect(r"paste dimmed", 10, mark=mark, what="the dimmed menu item")

    def from_dimmed():
        vm.key("f10")
        time.sleep(0.5)
        vm.click_text("Paste")                          # the dimmed row: nothing happens (Enter would skip it)
        vm.key("esc")
        vm.key("b")

    answer(vm, "a dimmed Paste cannot be chosen", from_dimmed, f"paste background {refused}")

    def slow_paste(name, meanwhile, want):
        """Ctrl+V, then `meanwhile` while the program waits, then its reads."""
        vm.key("s")
        mark = vm.mark()
        vm.key("ctrl", "v")
        vm.expect(r"paste waiting", 10, mark=mark, what=name)
        meanwhile()
        try:
            got = vm.expect(r"paste key [^\r\n]*", 10, mark=mark, what=name).group(0)
        except Exception as e:  # noqa: BLE001
            got = str(e)
        check(name, got == want, got)
        return mark

    slow_paste("a paste still holds 0.7 s later", lambda: None, f"paste key intime {pasted}")

    def dialog():
        vm.send("sessioncall ask user-add zed &\r")
        time.sleep(0.2)
        vm.key("esc")                                   # cancels the administrator dialog

    mark = slow_paste("a dialog of the system ends it, also when it is gone again", dialog,
                      f"paste key intime {nothing}")
    vm.expect(r"admin \d+", 10, mark=mark, what="the dialog's answer")
    time.sleep(1)                                       # keys are dropped for a moment after a dialog closes

    mark = vm.mark()
    vm.send("passwd tester\r")
    for prompt in ("New password: ", "Retype new password: "):
        vm.expect(prompt, 40, mark=mark, what="passwd's prompt")
        mark = vm.mark()
        vm.send(PASSWORD + "\r")
    vm.expect(r"updated successfully", 40, mark=mark)

    def lock():
        vm.send("session lock\r")
        time.sleep(0.15)
        # all of it in one go: the unlock must fit into the paste's second
        vm.qmp_cmd("input-send-event", events=[{"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": k}}}
                                               for k in [*PASSWORD, "ret"] for down in (True, False)])

    slow_paste("the lock screen ends it, also after unlocking", lock, f"paste key intime {nothing}")
    check("and the screen was unlocked again", "active, user tester" in vm.out("session"))

    vm.send("su tester\r")
    time.sleep(1)
    answer(vm, "injected Ctrl+V gets nothing", lambda: injected_paste(vm), f"paste key {nothing}")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--dir", help="where the disk goes (default: a temporary folder)")
    parser.add_argument("build")
    args = parser.parse_args()
    out = Path(args.dir or tempfile.mkdtemp(prefix="paste-test-"))
    out.mkdir(parents=True, exist_ok=True)
    vm = Vm(str(out), kernel=str(Path(args.build) / load_arch().KERNEL), name="paste")
    vm.disk_mb = 256
    try:
        vm.boot(fresh_disk=True, timeout=90)
        run(vm)
    finally:
        vm.stop()
        vm.cleanup()
        for disk in out.glob("paste*.img"):
            os.unlink(disk)
    print(f"paste-test: {len(failed)} failed")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
