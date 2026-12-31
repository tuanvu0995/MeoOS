#!/usr/bin/env python3
"""Screenshots of Software's Repositories and Available tabs and of the windows around them, dark and light, for the
design comparison.

  repo_shots.py <build dir> <out dir>

The build must be: make BUILD=<build dir> GUI_W=1280 GUI_H=800, with "make pkg APP=hello-pkg" and the senfs tool."""
import os, re, shutil, subprocess, sys, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import repo_qemu_test as r  # noqa: E402
import design_shots as d  # noqa: E402

q = r.q
# on the 1280 x 800 screen: "Add...", the Remove button and the middle of the first row; "Add" of the question about a
# repository whose address takes two lines; Install in the first row of Available
ADD, REMOVE, ROW = (824, 506), (823, 271), (560, 271)
CONFIRM_ADD, INSTALL = (733, 461), (818, 271)
# longer than one line of the windows that show it
LONG = "/data/repositories/third-party/stable"
AWAY = (1250, 780)


def keys(vm, text):
    names = {"/": "slash", "-": "minus"}
    r.type_text(vm, [names.get(c, c) for c in text])


def look(vm, name, at=AWAY):
    d.pointer(vm, *at)
    time.sleep(1)
    vm.shot(name)


def open_software(vm, tab="repositories"):
    vm.sh("software --%s &" % tab)
    time.sleep(6)


def close_software(vm):
    for pid in re.findall(r"^\s*(\d+)\s.*\ssoftware\s", vm.sh("cat /proc/procs")[1], re.M):
        vm.sh("kill %s" % pid)
    time.sleep(1)


def click(vm, at):
    d.pointer(vm, *at, click=True)
    time.sleep(3)
    d.pointer(vm, *AWAY)


def esc(vm):
    r.type_text(vm, ["esc"])
    time.sleep(2)


def theme(vm, name):
    vm.sh("settings set ui.dark %d" % (name == "dark"))
    time.sleep(2)


def signers_dialog(vm, name):
    """The window of the system when a repository's signers changed, which "pkg refresh" brings up."""
    p = vm.pos()
    before = r.pixel(vm, 20, 300)
    vm.ser.sendall(b'pkg refresh; echo @@"$?"@@\r')
    # the system dims the screen behind its window; a refusal would leave it as it is, and the picture empty
    r.note(r.wait_for(lambda: r.pixel(vm, 20, 300) != before), "%s: the window about new signers opens" % name)
    time.sleep(1)
    look(vm, name)
    r.type_text(vm, ["esc"])
    vm.expect(r"@@(\d+)@@\r?\n", 90, p)
    time.sleep(2)


def main():
    shutil.rmtree(q.OUT, ignore_errors=True)
    os.makedirs(q.OUT)
    subprocess.check_call([q.SENFS, "mkfs", q.DISK, "--create", "128M"], stdout=subprocess.DEVNULL)
    a, b, c, dd, other, new_signer, e = (os.urandom(32) for _ in range(7))
    signer = os.urandom(32)
    one = lambda ident: {ident + ".c3pkg": r.package(ident, "1.0.0", signer)}                  # noqa: E731
    tool = one("tool")
    two = dict(tool, **one("paint"))
    r.site("/data/a", "Example", a, signer, 1, two)
    r.site("/data/b", "Workshop", b, signer, 1, one("sketch"))
    r.site("/data/c", "Studio", c, signer, 1, one("tide"))
    r.site(LONG, "Third", dd, signer, 1, tool)
    r.site("/data/e", "Archive", e, signer, 1, dict(one("atlas"), **one("ledger")))
    r.site("/data/a-otherkey", "Example", other, signer, 2, two)
    r.site("/data/c-signers", "Studio", c, new_signer, 2, {"tide.c3pkg": r.package("tide", "2.0.0", new_signer)})
    r.put("/data/badsig", os.urandom(64))
    vm = q.Vm()
    try:
        vm.boot()
        r.administrator(vm)
        for name in ("dark", "light"):
            theme(vm, name)
            open_software(vm)
            look(vm, "%s-tab-empty" % name)
            close_software(vm)
        for folder in ("a", "b", "c", "e"):
            r.with_dialog(vm, "pkg repo add /data/%s" % folder, r.PASSWORD, "setup")
        must = q.must
        for name in ("dark", "light"):
            theme(vm, name)
            open_software(vm)
            look(vm, "%s-tab-row-hover" % name, ROW)
            close_software(vm)
            vm.sh("software &")                                   # the Installed tab
            time.sleep(6)
            look(vm, "%s-installed" % name)
            close_software(vm)
            open_software(vm, "available")
            look(vm, "%s-available" % name)
            close_software(vm)
            open_software(vm)
            click(vm, ADD)
            look(vm, "%s-add-field" % name)
            keys(vm, LONG)
            r.type_text(vm, ["ret"])
            time.sleep(5)
            look(vm, "%s-add-name" % name)
            click(vm, CONFIRM_ADD)                                # the system's window: the whole address
            look(vm, "%s-add-approval" % name)
            esc(vm)
            click(vm, ADD)
            keys(vm, "/data/none")
            r.type_text(vm, ["ret"])
            time.sleep(5)
            look(vm, "%s-add-error" % name)
            esc(vm)
            click(vm, REMOVE)
            look(vm, "%s-remove-approval" % name)
            esc(vm)
            close_software(vm)
        for name in ("dark", "light"):
            theme(vm, name)
            must(vm, "mkdir -p /data/keep; rm -rf /data/keep/*; "
                     "cp -r /data/a /data/b /data/c /data/e /data/keep/")
            # installing asks an administrator only of who is not root
            p = vm.pos()
            vm.ser.sendall(("su %s\r" % r.ADMIN).encode())
            vm.expect(r"[#$] ", 10, p)
            open_software(vm, "available")
            click(vm, INSTALL)
            time.sleep(3)
            look(vm, "%s-install-approval" % name)
            esc(vm)
            esc(vm)                                               # the window that says it was not approved
            close_software(vm)
            p = vm.pos()
            vm.ser.sendall(b"exit\r")
            vm.expect(r"# ", 10, p)
            must(vm, "rm /data/c/*; cp /data/c-signers/* /data/c/")
            signers_dialog(vm, "%s-new-signers-approval" % name)
            open_software(vm)
            look(vm, "%s-tab-new-signers" % name)                 # refused above: asked again at the next update
            close_software(vm)
            # one repository with another key, one gone, one whose list is not signed by it
            must(vm, "rm /data/a/*; cp /data/a-otherkey/* /data/a/; rm -r /data/b; cp /data/badsig /data/c/repo.list.sig")
            open_software(vm)
            look(vm, "%s-tab-problems" % name)
            close_software(vm)
            # every list under another key, so that the first row has View... whichever repository it is
            must(vm, "for d in a b c e; do mkdir -p /data/$d; rm -f /data/$d/*; cp /data/a-otherkey/* /data/$d/; done")
            open_software(vm)
            click(vm, REMOVE)
            time.sleep(5)
            look(vm, "%s-new-key" % name)
            esc(vm)
            close_software(vm)
            must(vm, "rm /data/a/* /data/b/* /data/c/*; cp /data/keep/a/* /data/a/; cp /data/keep/b/* /data/b/; "
                     "cp /data/keep/c/* /data/c/; cp /data/keep/e/* /data/e/")
    finally:
        vm.kill()
        shutil.rmtree(vm.dir, ignore_errors=True)
    if False in q.results:
        sys.exit("a check failed")
    os.unlink(q.DISK)


if __name__ == "__main__":
    main()
