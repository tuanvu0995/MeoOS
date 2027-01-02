#!/usr/bin/env python3
"""Software's Available and Repositories tabs on QEMU, by clicks and keys: add a repository, install from it and
update as an ordinary user with an administrator's password; then its key changes, and it is removed.

    make BUILD=build-arm64 pkg APP=hello-pkg && make -C senfs tool
    python3 tools/c3pkg/software_repo_test.py build-arm64 [output dir]

The screen is 800 x 600 and Software's window at its first position. Screenshots go to the output directory."""
import os, re, shutil, subprocess, sys, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import repo_qemu_test as r  # noqa: E402

q, c3pkg, note, must = r.q, r.q.c3pkg, r.note, r.must
# the tab strip, "Add..." and the first row's button of each tab
TAB_AVAILABLE, TAB_REPOSITORIES = (196, 101), (294, 101)
ADD, REMOVE = (578, 384), (583, 149)
INSTALL = (575, 175)    # the media codecs are offered in the first row (docs/packages/codecs.md): the repository's app is second
CONFIRM_ADD, CONTINUE_ERROR = (493, 329), (475, 305)
LAST_REMOVE, ASK_REMOVE = (575, 384), (483, 299)
FILE_INSTALL = (479, 299)                                             # Install in the question about a file


def keys(vm, text):
    r.type_text(vm, [{"/": "slash", "-": "minus"}.get(c, c) for c in text])


def click(vm, at, wait=3):
    vm.click(*at)
    time.sleep(wait)


def button(vm, at):
    """Is there a colored button at `at`: the confirming one of a question?"""
    x, y = at
    def seen():
        px = r.pixel(vm, x - 14, y - 6)
        return max(px) - min(px) > 40
    ok = r.wait_for(seen)
    time.sleep(1)
    return ok


def approve(vm, shot, password=r.PASSWORD):
    """Answer the system's Administrator window; "" cancels it."""
    r.wait_for(lambda: r.dimmed(vm))
    time.sleep(1)
    vm.shot(shot)
    if password:
        keys(vm, password)
        r.type_text(vm, ["ret"])
    else:
        r.type_text(vm, ["esc"])
    r.wait_for(lambda: not r.dimmed(vm))
    time.sleep(3)


def installed(vm):
    return dict(re.findall(r"^([a-z0-9-]+)\s+(\d+\.\d+\.\d+)\s+\d+", vm.sh("pkg list")[1], re.M))


def from_file(vm):
    """Software <file>, as root: install a package file, then its newer version."""
    for name, version, what in (("v1", "1.0.0", "installs"), ("v2", "2.0.0", "updates")):
        vm.sh("software /data/files/%s.c3pkg &" % name)
        asked = button(vm, FILE_INSTALL)
        vm.shot("0-file-%s" % name)
        click(vm, FILE_INSTALL, 1)
        r.wait_for(lambda: installed(vm).get("filetool") == version)
        note(asked and installed(vm).get("filetool") == version,
             "Software <file> asks and %s the package" % what, str(installed(vm)))
        for pid in re.findall(r"^\s*(\d+)\s.*\ssoftware\s", vm.sh("cat /proc/procs")[1], re.M):
            vm.sh("kill %s" % pid)
        time.sleep(1)


def file_as_user(vm):
    """Software <file> as a user who is not root: the system's Administrator window, then the install."""
    vm.sh("software /data/files/v1.c3pkg &")
    button(vm, FILE_INSTALL)
    vm.shot("0-user-file-ask")                                        # a third party's: no Source row
    click(vm, FILE_INSTALL, 1)
    approve(vm, "0-user-file-admin-cancelled", "")
    note("filetool" not in installed(vm), "a file is not installed without an administrator")
    r.type_text(vm, ["esc"])                                          # the window that says so
    time.sleep(3)
    for pid in re.findall(r"^\s*(\d+)\s.*\ssoftware\s", vm.sh("cat /proc/procs")[1], re.M):
        vm.sh("kill %s" % pid)
    time.sleep(1)
    vm.sh("software /data/files/v1.c3pkg &")
    button(vm, FILE_INSTALL)
    click(vm, FILE_INSTALL, 1)
    approve(vm, "0-user-file-admin")
    r.wait_for(lambda: installed(vm).get("filetool") == "1.0.0")
    note(installed(vm).get("filetool") == "1.0.0", "with the password, Software installs the file for that user",
         str(installed(vm)))
    time.sleep(2)
    vm.shot("0-user-file-installed")
    remove_as_user(vm)
    for pid in re.findall(r"^\s*(\d+)\s.*\ssoftware\s", vm.sh("cat /proc/procs")[1], re.M):
        vm.sh("kill %s" % pid)
    time.sleep(1)


def remove_as_user(vm):
    """Remove in the Installed list, by the same user: the Administrator window, then the app is gone."""
    for pid in re.findall(r"^\s*(\d+)\s.*\ssoftware\s", vm.sh("cat /proc/procs")[1], re.M):
        vm.sh("kill %s" % pid)
    time.sleep(1)
    for password, shot in (("", "0-user-remove-cancelled"), (r.PASSWORD, "0-user-remove")):
        vm.sh("software &")
        time.sleep(6)
        vm.scroll_down(300, 250)
        click(vm, LAST_REMOVE)                                        # the package is the last row
        click(vm, ASK_REMOVE, 1)
        approve(vm, shot, password)
        if password:
            r.wait_for(lambda: "filetool" not in installed(vm))
            note("filetool" not in installed(vm), "with the password, Software removes the app for that user")
        else:
            note("filetool" in installed(vm), "an app is not removed without an administrator")
            r.type_text(vm, ["esc"])                                  # the window that says so
            time.sleep(3)
        for pid in re.findall(r"^\s*(\d+)\s.*\ssoftware\s", vm.sh("cat /proc/procs")[1], re.M):
            vm.sh("kill %s" % pid)
        time.sleep(1)


def checks(vm):
    r.administrator(vm)
    from_file(vm)
    must(vm, "pkg remove filetool")
    p = vm.pos()
    vm.ser.sendall(("su %s\r" % r.ADMIN).encode())                   # Software runs as an ordinary user
    vm.expect(r"[#$] ", 10, p)
    file_as_user(vm)
    vm.sh("software --repositories &")
    time.sleep(6)

    click(vm, ADD)
    keys(vm, "/data/none")
    r.type_text(vm, ["ret"])
    button(vm, CONTINUE_ERROR)                                        # the window opens again, with why
    vm.shot("1-add-error")
    note("no repositories" in vm.sh("pkg repo")[1], "a bad address adds nothing; the window says why (1-add-error.png)")
    r.type_text(vm, ["esc"])
    time.sleep(2)

    click(vm, ADD)
    keys(vm, "/data/site")
    r.type_text(vm, ["ret"])
    button(vm, CONFIRM_ADD)
    vm.shot("2-add-confirm")
    click(vm, CONFIRM_ADD, 1)
    approve(vm, "3-approve-add")
    r.wait_for(lambda: "Example" in vm.sh("pkg repo")[1])
    out = vm.sh("pkg repo")[1]
    time.sleep(3)
    note("Example" in out, "Add..., the confirmation and the password add the repository", out)

    click(vm, TAB_AVAILABLE, 12)
    vm.shot("4-available")
    click(vm, INSTALL, 4)
    approve(vm, "5-approve-install-cancelled", "")
    note("tool" not in installed(vm), "Install without an administrator installs nothing")
    r.type_text(vm, ["esc"])                                          # the window that says so
    time.sleep(3)
    click(vm, INSTALL, 4)
    approve(vm, "6-approve-install")
    r.wait_for(lambda: "tool" in installed(vm))
    time.sleep(3)
    out = vm.sh("cat /data/apps/tool/pkg.info")[1]
    note(installed(vm).get("tool") == "1.0.0" and "repo=" in out and "vendor=0" in out,
         "Install, with the password, installs from the repository as a third party's app", out)
    vm.shot("7-installed")

    p = vm.pos()
    vm.ser.sendall(b"exit\r")
    vm.expect(r"# ", 10, p)
    must(vm, "rm /data/site/*; cp /data/v2/* /data/site/; pkg refresh")
    p = vm.pos()
    vm.ser.sendall(("su %s\r" % r.ADMIN).encode())
    vm.expect(r"[#$] ", 10, p)
    click(vm, TAB_REPOSITORIES, 3)
    click(vm, TAB_AVAILABLE, 12)                                      # asks again
    vm.shot("8-update-offered")
    click(vm, INSTALL, 4)
    approve(vm, "9-approve-update")
    r.wait_for(lambda: installed(vm).get("tool") == "2.0.0")
    note(installed(vm).get("tool") == "2.0.0", "Update brings the newer version of the same repository", str(installed(vm)))

    click(vm, (108, 101), 4)
    vm.shot("10-installed-with-source")

    p = vm.pos()
    vm.ser.sendall(b"exit\r")
    vm.expect(r"# ", 10, p)
    must(vm, "rm /data/site/*; cp /data/otherkey/* /data/site/")
    p = vm.pos()
    vm.ser.sendall(("su %s\r" % r.ADMIN).encode())
    vm.expect(r"[#$] ", 10, p)
    st, out = vm.sh("pkg install tool", 60)
    note(st != 0 and "key changed" in out, "a changed key stops installs", out)
    click(vm, TAB_REPOSITORIES, 12)
    vm.shot("11-key-changed")
    click(vm, REMOVE, 8)                                              # View... stands where Remove stood
    vm.shot("12-new-key")
    note(button(vm, CONFIRM_ADD), "View... shows the old and the new key (12-new-key.png)")
    click(vm, CONFIRM_ADD, 1)                                         # Remove
    approve(vm, "13-approve-remove")
    r.wait_for(lambda: "no repositories" in vm.sh("pkg repo")[1])
    out = vm.sh("pkg repo; pkg list")[1]
    note("no repositories" in out and "tool" in out, "Remove forgets the repository and keeps its app", out)
    vm.shot("14-repositories-empty")


def main():
    shutil.rmtree(q.OUT, ignore_errors=True)
    os.makedirs(q.OUT)
    subprocess.check_call([q.SENFS, "mkfs", q.DISK, "--create", "128M"], stdout=subprocess.DEVNULL)
    key, signer, other = os.urandom(32), os.urandom(32), os.urandom(32)
    system = c3pkg.load_seed(os.path.join(q.BUILD, "keys", "pkg-test.key"))       # trusted by the image
    for name, version in (("v1", "1.0.0"), ("v2", "2.0.0")):
        r.put("/data/files/%s.c3pkg" % name, r.package("filetool", version, system))
    r.site("/data/site", "Example", key, signer, 1, {"tool.c3pkg": r.package("tool", "1.0.0", signer)})
    r.site("/data/v2", "Example", key, signer, 2, {"tool.c3pkg": r.package("tool", "2.0.0", signer)})
    r.site("/data/otherkey", "Example", other, signer, 3, {"tool.c3pkg": r.package("tool", "2.0.0", signer)})
    vm = q.Vm()
    try:
        vm.boot()
        checks(vm)
    finally:
        vm.kill()
        shutil.rmtree(vm.dir, ignore_errors=True)
    os.unlink(q.DISK)
    print("\n%d checks, %d failed" % (len(q.results), q.results.count(False)))
    sys.exit(1 if False in q.results else 0)


if __name__ == "__main__":
    main()
