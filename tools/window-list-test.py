#!/usr/bin/env python3
"""The list of open windows from a sandboxed third-party app (sdk/include/win.h, docs/graphics/gui.md "The list of open
windows"): system calls, Rust wrapper and permission, in QEMU.

usage: tools/window-list-test.py [build directory] [--shot DIR] [--allow X Y]      (default: build-sdk)

Builds tools/winprobe/main.rs as an SDK app, runs it with `meoapp`'s own machinery and drives it with keys. With
--allow X Y the permission is given by a click at that screen position on the Allow button of the question;
without it the `sandbox` command gives it. --shot keeps a screenshot of the question in DIR."""
import os
import re
import shutil
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.realpath(__file__)))


def option(args, name, count):
    if name not in args:
        return None
    i = args.index(name)
    values = args[i + 1:i + 1 + count]
    del args[i:i + 1 + count]
    return values


argv = sys.argv[1:]
shot, allow = option(argv, "--shot", 1), option(argv, "--allow", 2)
os.environ["MEOAPP_BUILD"] = os.path.abspath(argv[0] if argv else os.path.join(ROOT, "build-sdk"))
sys.path.insert(0, os.path.join(ROOT, "sdk"))
from meoapplib import ops, project, session  # noqa: E402
from meoapplib.target import APP_USER, open_target  # noqa: E402

work = tempfile.mkdtemp(prefix="winprobe-")
app = os.path.join(work, "winprobe")
project.new(app, "winprobe", "Window Probe", "minimal")
shutil.copy(os.path.join(ROOT, "tools", "winprobe", "main.rs"), os.path.join(app, "src", "main.rs"))
conf = os.path.join(app, "package.conf")
with open(conf) as f:
    text = f.read().replace("permissions =", "permissions = windows, window-thumbnails")
with open(conf, "w") as f:
    f.write(text)

failed = 0


def check(name, ok, detail=""):
    global failed
    print(("ok   " if ok else "FAIL ") + name + ("" if ok or not detail else "\n     " + detail[-800:]))
    failed += 0 if ok else 1


ops.run(app, session_name="winprobe", boot_timeout=180)
s = session.find("winprobe", None)
t = open_target(s)


def press(key, seconds=4):
    """Press a key in the probe and return what the console printed in the next seconds."""
    start = t.log_size()
    ops.key("winprobe", app, [key])
    time.sleep(seconds)
    return t.log(start)[0]


def start_other():
    """Start a window of another program; its pid is what the shell prints for a background job."""
    out = t.shell("clock &")
    return int(re.search(r"\[(\d+)\]", out).group(1))


def kill(pid):
    t.shell("kill %d" % pid)


def other_window():
    """Open and close a window of another program of the same user; return what was printed meanwhile."""
    start = t.log_size()
    pid = start_other()
    time.sleep(3)
    kill(pid)
    time.sleep(3)
    return t.log(start)[0]


def set_password(password):
    """Give the signed-in account a password, which the lock screen then asks for (root, two questions)."""
    t.shell("exit")
    for text, answer in (("passwd %s\r" % APP_USER, "New password: "), (password + "\r", "Retype new password: "),
                         (password + "\r", "updated successfully")):
        start = t.log_size()
        with t.typing(text):
            found = t.wait_for(answer, 40, start)[0]
        if not found:
            sys.exit("window-list-test: passwd did not print %r" % answer)
    t.shell("su %s" % APP_USER)


def as_root(command):
    t.shell("exit")
    out = t.shell(command)
    t.shell("su %s" % APP_USER)
    return out


try:
    time.sleep(2)
    as_root("sandbox deny winprobe windows %s" % APP_USER)
    out = press("l")
    check("denied: list() answers nothing", "probe: list none" in out, out)
    out = press("h")
    check("denied: every call fails", "probe: hostile [-1, -1, -1, -1, -1, -1, -1]" in out, out)
    out = other_window()
    check("denied: no event", "probe: event" not in out, out)

    as_root("sandbox ask winprobe windows %s" % APP_USER)
    start = t.log_size()
    ops.key("winprobe", app, ["l"])
    time.sleep(3)
    if shot:
        ops.screenshot("winprobe", app, os.path.join(os.path.abspath(shot[0]), "question.png"))
    check("not decided: the call waits for the user's answer", "probe: list" not in t.log(start)[0], t.log(start)[0])
    if allow:
        ops.click("winprobe", app, int(allow[0]), int(allow[1]))
        time.sleep(4)
        check("the click on Allow answers the waiting call", "probe: win " in t.log(start)[0], t.log(start)[0])
    else:
        as_root("sandbox allow winprobe windows %s" % APP_USER)
        ops.key("winprobe", app, ["esc"])
        time.sleep(4)
    out = press("l")
    check("allowed: its own window is listed", "probe: list " in out and "app=winprobe " in out, out)
    out = press("h")
    check("allowed: bad pointers and counts are refused", "probe: hostile [-1, -1, -1, -1, -1, -1, -1]" in out, out)
    as_root("sandbox deny winprobe window-thumbnails %s" % APP_USER)
    out = press("t")
    check("no thumbnail without its permission", "probe: thumb none Refused" in out, out)
    as_root("sandbox allow winprobe window-thumbnails %s" % APP_USER)
    out = press("t")
    check("thumbnail: 320x200 reduced to 80x50", "probe: thumb 80x50 4000" in out, out)
    time.sleep(2)
    empty = re.findall(r"probe: thumb 80x50 4000 sum=(\d+)", press("t"))
    press("p")
    out = press("t")
    check("a password field: no thumbnail", "probe: thumb none Refused" in out, out)
    press("v")
    out = press("t")
    check("shown as text: still none", "probe: thumb none Refused" in out, out)
    press("p")
    out = press("t")
    check("the field is gone: a thumbnail again", "probe: thumb 80x50" in out, out)
    press("p")                                              # the field again, then gone while pictures are asked
    start = t.log_size()
    ops.key("winprobe", app, ["p"])
    for _ in range(8):
        ops.key("winprobe", app, ["t"])
        time.sleep(0.2)
    time.sleep(4)
    sums = re.findall(r"probe: thumb 80x50 4000 sum=(\d+)", t.log(start)[0])
    check("after the field is gone no picture shows it", sums and set(sums) == set(empty), "%s / %s" % (empty, sums))
    # a new window takes the keyboard, so the probe is told to list later, while the other window is open
    start = t.log_size()
    ops.key("winprobe", app, ["w"])
    time.sleep(1)
    pid = start_other()
    time.sleep(12)
    out = t.log(start)[0]
    check("allowed: an event for a new window", "probe: event" in out, out)
    check("allowed: the other app with its name and icon", "app=clock " in out and "icon=14408" in out, out)
    start = t.log_size()
    kill(pid)
    time.sleep(3)
    check("allowed: an event for a closed window", "probe: event" in t.log(start)[0], t.log(start)[0])
    start = t.log_size()
    ops.key("winprobe", app, ["k"])
    time.sleep(1)
    pid = int(re.search(r"\[(\d+)\]", t.shell("keyapp &")).group(1))
    time.sleep(12)
    out = t.log(start)[0]
    check("no thumbnail of KeyApp", "probe: thumb none Refused" in out, out)
    kill(pid)                                               # the probe gets the keys again
    time.sleep(2)

    as_root("sandbox deny winprobe windows %s" % APP_USER)
    time.sleep(1)
    out = other_window()
    check("denied again: events stop", "probe: event" not in out, out)

    as_root("sandbox allow winprobe windows %s" % APP_USER)
    set_password("probe-secret")
    start = t.log_size()
    ops.key("winprobe", app, ["w"])
    time.sleep(2)
    as_root("session lock")
    time.sleep(10)
    out = t.log(start)[0]
    check("locked: the list is empty", "probe: list 0" in out, out)
    start = t.log_size()
    ops.type_text("winprobe", app, "probe-secret")
    ops.key("winprobe", app, ["enter"])
    time.sleep(6)
    check("unlocked: an event follows the empty answer", "probe: event" in t.log(start)[0], t.log(start)[0])
except BaseException:
    print("--- console ---\n" + t.log(max(0, t.log_size() - 3000))[0])
    raise
finally:
    ops.stop("winprobe", app)
    shutil.rmtree(work, ignore_errors=True)

print("FAILED: %d" % failed if failed else "all window list tests passed")
sys.exit(1 if failed else 0)
