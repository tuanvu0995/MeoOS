#!/usr/bin/env python3
"""Test of web passwords through KeyApp in the running system (docs/security/keyapp-design.md, "Web passwords"), with the
test program user/tests/webpwtest.c installed as a package signed by the vendor: a save asks in KeyApp's own window
and takes the login password once; a fill then takes one click and gives back what this program saved; the same
origin over http gets nothing; a bad origin, a late fill and the program outside its package are refused; a
cancelled question and a locked screen end without a password, and after the lock the password is asked again.

usage: python3 tools/keyapp-web-test.py [--dir DIR] BUILD

BUILD is a test image (`make TEST=1 TESTS=1 BUILD=<dir>` with the SOC of ARCH). The machine's disk lies in DIR and
is removed at the end."""
import argparse
import os
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tests"))
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'sdk', 'tools'))   # the SDK's tools
import c3pkg  # noqa: E402
from c3test.vm import Vm, load_arch  # noqa: E402

PASSWORD = "pppppp"                                     # as short as passwd takes it
APP = "meo-webpw"                                       # "meo-": an id only the vendor may sign
failed = []


def check(name, ok, detail=""):
    print(("ok   " if ok else "FAIL ") + name + ("" if ok or not detail else f"\n     {detail}"), flush=True)
    if not ok:
        failed.append(name)


def line(vm, name, act, pattern, want, timeout=30):
    """Do something and compare the line the program then prints."""
    mark = vm.mark()
    act()
    try:
        got = vm.expect(pattern + r"[^\r\n]*", timeout, mark=mark, what=name).group(0)
    except Exception as e:  # noqa: BLE001  (a missing line is one failed check, not the end of the test)
        got = str(e)
    check(name, got == want, got)


def dialog(vm):
    """KeyApp's question, once it is up and its buttons work."""
    vm.wait_text("Kept in KeyApp", timeout=30)
    time.sleep(0.8)


def make_disk(vm, build, out):
    senfs = out / "senfs-host" / "senfs"
    subprocess.run(["make", "-C", str(ROOT / "senfs"), "tool", "BUILD=" + str(out / "senfs-host")], check=True,
                   capture_output=True)
    subprocess.run([senfs, "mkfs", vm.disk, "--create", "256M"], check=True, stdout=subprocess.DEVNULL)
    key = c3pkg.load_seed(str(build / "keys" / "pkg-test-vendor.key"))
    program = (build / "sysimg" / "webpwtest.elf").read_bytes()
    package = out / (APP + ".c3pkg")
    arch = "x86_64" if os.environ.get("ARCH") == "amd64" else "aarch64"
    package.write_bytes(c3pkg.pack({"id": APP, "name": "WebPw", "version": "1.0.0"}, [("app.elf", program)], key, arch))
    subprocess.run([senfs, "put", vm.disk, package, f"/data/inbox/{APP}.c3pkg", "--parents"], check=True,
                   stdout=subprocess.DEVNULL)


def run(vm):
    vm.need_hooks()
    vm.out(f"pkg install /data/inbox/{APP}.c3pkg")
    check("the screen is signed in", "active, user tester" in vm.out("session"))
    mark = vm.mark()
    vm.send("passwd tester\r")
    for prompt in ("New password: ", "Retype new password: "):
        vm.expect(prompt, 60, mark=mark, what="passwd's prompt")
        mark = vm.mark()
        vm.send(PASSWORD + "\r")
    vm.expect(r"updated successfully", 60, mark=mark)
    vm.send("su tester\r")                              # the app runs as the user at the screen
    time.sleep(1)
    vm.launch(APP, title="WebPw", timeout=60)
    time.sleep(1)
    asked, ended = r"webpw ask ", r"webpw end "
    key = lambda c: (lambda: vm.key(c))                 # noqa: E731

    line(vm, "a bad origin is refused", key("x"), asked, "webpw ask -22")
    line(vm, "a fill long after the key press is refused", key("l"), asked, "webpw ask -1")
    nothing = "webpw end 5 take=-2 account=[] secret=[] again=-2"
    line(vm, "with no vault a fill finds nothing, without a question", key("f"), ended, nothing)

    line(vm, "a save is taken", key("s"), asked, "webpw ask 0")
    dialog(vm)
    check("KeyApp shows the whole origin", vm.has_text("https://shop.example"))

    def unlock():
        vm.type(PASSWORD)
        vm.key("ret")

    line(vm, "saved after the login password", unlock, ended,
         "webpw end 1 take=0 account=[sam] secret=[] again=-2", 90)
    time.sleep(1)

    line(vm, "a fill is taken", key("f"), asked, "webpw ask 0")
    dialog(vm)
    check("no password is asked again", not vm.has_text("Login password"))
    line(vm, "one click fills", lambda: vm.click_text("Fill"), ended,
         "webpw end 2 take=0 account=[sam] secret=[hunter2] again=-2")
    time.sleep(1)

    line(vm, "the same host over http has nothing", key("o"), ended, nothing)

    line(vm, "a second save of the account", key("u"), asked, "webpw ask 0")
    dialog(vm)
    check("asks to update", vm.has_text("Update password?"))
    line(vm, "and is saved", lambda: vm.click_text("Save"), ended,
         "webpw end 1 take=0 account=[sam] secret=[] again=-2")
    time.sleep(1)
    vm.key("f")
    dialog(vm)
    line(vm, "the new password is filled", lambda: vm.click_text("Fill"), ended,
         "webpw end 2 take=0 account=[sam] secret=[hunter3] again=-2")
    time.sleep(1)

    line(vm, "a question can be taken back", key("c"), r"webpw cancel ", "webpw cancel 0")
    time.sleep(1.5)
    check("and its window goes", not vm.has_text("Kept in KeyApp"))

    mark = vm.mark()
    vm.key("t")
    vm.expect(r"webpw ask 0[\s\S]*webpw ask -1", 30, mark=mark, what="one press, one save")
    check("one key press asks for one save", True)
    time.sleep(1.5)

    line(vm, "Cancel ends without a password", lambda: (vm.key("f"), dialog(vm), vm.click_text("Cancel")), ended,
         "webpw end 0 take=-2 account=[] secret=[] again=-2")
    time.sleep(1)

    vm.send("exit\r")                                   # root again
    time.sleep(1)
    vm.out("session lock")
    time.sleep(3)
    check("no KeyApp holds the vault after a lock", "keyapp" not in vm.tasks().values(), vm.tasks())
    vm.type(PASSWORD)
    vm.key("ret")
    time.sleep(2)
    check("the screen is unlocked again", "active, user tester" in vm.out("session"))
    vm.key("f")
    dialog(vm)
    check("and the password is asked again", vm.has_text("Login password"))
    vm.key("esc")
    time.sleep(1)

    vm.key("u")
    dialog(vm)
    vm.type(PASSWORD)
    vm.key("ret")
    vm.wait_text("Update password?", timeout=90)
    check("a save that replaces a password asks first, also after unlocking", True)
    time.sleep(1)
    line(vm, "and saves when told", lambda: vm.click_text("Save"), ended,
         "webpw end 1 take=0 account=[sam] secret=[] again=-2")
    time.sleep(1)

    keyapp_window(vm)

    mark = vm.mark()
    vm.send("su tester\r")
    time.sleep(1)
    vm.send("cp /data/apps/%s/app.elf /home/tester/loose; /home/tester/loose &\r" % APP)
    vm.expect(r"webpw ready", 30, mark=mark, what="the loose copy")
    time.sleep(1.5)
    line(vm, "the same program outside its package may not ask", key("s"), asked, "webpw ask -1")


def keyapp_window(vm):
    """KeyApp's own window shows what was saved, and its own saves and deletes go through the same lock."""
    vm.send("su tester\r")
    time.sleep(1)
    vm.launch("keyapp", title="KeyApp", timeout=60)
    time.sleep(1)
    vm.type(PASSWORD)
    vm.key("ret")
    vm.wait_text("Unlocked", timeout=90)
    check("the saved login is listed", vm.has_text("shop.exa", exact=False))
    vm.key("ctrl", "n")
    time.sleep(0.5)
    vm.type("Door")
    vm.key("ret")
    time.sleep(0.5)
    vm.screendump("window-new")
    vm.click_text("Save")
    vm.wait_text("Saved", timeout=30)
    check("an item added by hand is saved beside it", vm.has_text("Door") and vm.has_text("shop.exa", exact=False))
    vm.screendump("window")
    vm.key("ctrl", "l")
    time.sleep(1)
    vm.type(PASSWORD)
    vm.key("ret")
    vm.wait_text("Unlocked", timeout=90)
    check("and both are on disk", vm.has_text("Door") and vm.has_text("shop.exa", exact=False))
    vm.key("ctrl", "w")
    time.sleep(1)
    vm.send("exit\r")
    time.sleep(1)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--dir", help="where the disk goes (default: a temporary folder)")
    parser.add_argument("build")
    args = parser.parse_args()
    out = Path(args.dir or tempfile.mkdtemp(prefix="keyapp-web-test-"))
    out.mkdir(parents=True, exist_ok=True)
    build = Path(args.build)
    vm = Vm(str(out), kernel=str(build / load_arch().KERNEL), name="keyappweb")
    try:
        make_disk(vm, build, out)
        vm.boot(timeout=120)
        run(vm)
    finally:
        if failed and vm.proc is not None:
            vm.screendump("failed")
        vm.stop()
        vm.cleanup()
        for disk in out.glob("keyappweb*.img"):
            os.unlink(disk)
    print(f"{len(failed)} failed" if failed else "all passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
