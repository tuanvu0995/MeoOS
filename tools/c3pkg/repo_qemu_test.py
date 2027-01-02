#!/usr/bin/env python3
"""Package repositories (docs/packages/repositories.md) on QEMU: an administrator adds one in the system's dialog, installs
from it, updates its list, and everything a repository must not do is refused.

    make BUILD=build-arm64 pkg APP=hello-pkg && make -C senfs tool
    python3 tools/c3pkg/repo_qemu_test.py build-arm64 [output dir]

The repositories are folders on the data disk, made here with test keys by tools/c3repo.py; the dialog is answered
with real keyboard events. Uses the machinery of qemu_test.py; opens no network port."""
import datetime, os, re, shutil, subprocess, sys, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import qemu_test as q  # noqa: E402
import c3repo  # noqa: E402

c3pkg, c3sign, note, must = q.c3pkg, q.c3pkg.c3sign, q.note, q.must
ADMIN, PASSWORD = "alice", "secret12"                                  # letters and digits: QMP key names
UNTIL = datetime.date(2099, 1, 1)


def put(path, data):
    host = os.path.join(q.OUT, "put.tmp")
    open(host, "wb").write(data)
    subprocess.check_call([q.SENFS, "put", "--parents", q.DISK, host, path], stdout=subprocess.DEVNULL)
    os.unlink(host)


def package(ident, version, seed, extra=(), library=False):
    elf = open(os.path.join(q.BUILD, q.SAMPLE_ELF), "rb").read()
    conf = {"id": ident, "name": ident.title(), "version": version}
    files = [("app.deps", b"library 1\n"), ("lib/a.so", b"x")] if library else [("app.elf", elf)]
    return c3pkg.pack(conf, files + list(extra), seed, q.PKG_ARCH)


def site(folder, name, key, signer, serial, files, next_key=None, rename=None):
    """A repository on the disk: the package files, the list and its signature."""
    host = os.path.join(q.OUT, "site")
    shutil.rmtree(host, ignore_errors=True)
    os.makedirs(host)
    for f, data in files.items():
        open(os.path.join(host, f), "wb").write(data)
    listed = c3repo.make_list(host, key, name, "Test Owner", serial, UNTIL, [c3sign.public_key(signer).hex()],
                              c3sign.public_key(next_key).hex() if next_key else None)
    if rename:
        listed = listed.replace(*rename)
    open(os.path.join(host, "repo.list"), "wb").write(listed)
    open(os.path.join(host, "repo.list.sig"), "wb").write(c3repo.sign_list(key, listed))
    for f in os.listdir(host):
        put("%s/%s" % (folder, f), open(os.path.join(host, f), "rb").read())
    shutil.rmtree(host)


def fill_disk():
    seeds = {n: os.urandom(32) for n in ("key", "signer", "key2", "signer2", "key3", "key4", "key5")}
    key, signer = seeds["key"], seeds["signer"]
    system_key = c3pkg.load_seed(os.path.join(q.BUILD, "keys", "pkg-test.key"))     # trusted by the image
    base = {"tool.c3pkg": package("tool", "1.0.0", signer), "meo-x.c3pkg": package("meo-x", "1.0.0", signer),
            "lara.c3pkg": package("lara", "1.0.0", signer), "somelib.c3pkg": package("somelib", "1.0.0", signer, library=True),
            "other.c3pkg": package("other", "1.0.0", system_key), "hello-pkg.c3pkg": package("hello-pkg", "9.0.0", signer)}
    site("/data/site", "Example", key, signer, 5, base)
    site("/data/v2", "Example", key, signer, 6, dict(base, **{"tool.c3pkg": package("tool", "2.0.0", signer)}))
    site("/data/old", "Example", key, signer, 4, base)
    site("/data/stolen", "Example", seeds["key3"], signer, 7, base)
    site("/data/signers", "Example", key, seeds["signer2"], 8, {"tool.c3pkg": package("tool", "3.0.0", seeds["signer2"])})
    site("/data/second", "Second", seeds["key2"], signer, 1, {"tool.c3pkg": package("tool", "9.0.0", signer)})
    site("/data/reserved", "MeoOS", os.urandom(32), signer, 1, {})
    site("/data/posing", "Posing", os.urandom(32), signer, 1, {"tool.c3pkg": package("tool", "1.0.0", signer)},
         rename=(b"title Tool", b"title Settings"))
    # a repository that changes its key: announced, then used
    moved = {"mover.c3pkg": package("mover", "1.0.0", signer)}
    site("/data/turn1", "Mover", seeds["key4"], signer, 1, moved, next_key=seeds["key5"])
    site("/data/turn2", "Mover", seeds["key5"], signer, 2, {"mover.c3pkg": package("mover", "2.0.0", signer)})
    site("/data/turn0", "Mover", seeds["key5"], signer, 1, moved)
    site("/data/moving", "Mover", seeds["key4"], signer, 1, moved, next_key=seeds["key5"])
    # a list that offers, under one id, a file that holds another app
    site("/data/liar", "Liar", os.urandom(32), signer, 1, {"tool.c3pkg": package("tool", "1.0.0", signer)},
         rename=(b"package tool ", b"package innocent "))
    put("/data/inbox/tool.c3pkg", base["tool.c3pkg"])
    put("/data/inbox/hello-pkg.c3pkg", package("hello-pkg", "1.0.0", system_key))


def type_text(vm, text):
    for c in text:
        vm.q("send-key", keys=[{"type": "qcode", "data": c}], **{"hold-time": 40})
        time.sleep(0.15)


def wait_for(cond, seconds=90):
    """A loaded computer is slow: wait for what is expected, not for a fixed time."""
    end = time.time() + seconds
    while time.time() < end:
        if cond():
            return True
        time.sleep(0.5)
    return False


def pixel(vm, x, y):
    w, _, rgb = vm.shot("wait")
    return tuple(rgb[(y * w + x) * 3:(y * w + x) * 3 + 3])


def dimmed(vm):
    """Is the screen behind the system's Administrator window?"""
    return sum(pixel(vm, 20, 300)) < 450


def with_dialog(vm, cmd, answer, shot, wrong=False):
    """Run cmd, which asks for an administrator; answer the dialog with a password, or "" to cancel it. wrong: the
    dialog stays up after the password, and is then cancelled."""
    p = vm.pos()
    vm.ser.sendall((cmd + '; echo @@"$?"@@\r').encode())
    wait_for(lambda: dimmed(vm))
    time.sleep(1)
    vm.shot(shot)
    if answer:
        type_text(vm, answer)
        type_text(vm, ["ret"])
        if wrong:
            time.sleep(4)
            vm.shot(shot + "-after")
            type_text(vm, ["esc"])
    else:
        type_text(vm, ["esc"])
    m = vm.expect(r"@@(\d+)@@\r?\n", 60, p)
    with vm.lock:
        out = vm.buf[p:p + m.start()]
    vm.expect(r"[#$] ", 10, p + m.end())
    return int(m.group(1)), out


def replace_site(vm, source):
    must(vm, "rm /data/site/*; cp /data/%s/* /data/site/" % source)


def refused(vm, cmd, why, what):
    st, out = vm.sh(cmd, 60)
    note(st != 0 and why in out, what, out)


def administrator(vm):
    """An administrator with a password, signed in at the screen: what the dialog needs."""
    must(vm, "useradd %s" % ADMIN)
    p = vm.pos()
    vm.ser.sendall(("passwd %s\r" % ADMIN).encode())
    for prompt in (r"New password: ", r"Retype new password: "):
        vm.expect(prompt, 20, p)
        p = vm.pos()
        vm.ser.sendall((PASSWORD + "\r").encode())
    vm.expect(r"# ", 20, p)
    must(vm, "admin add %s" % ADMIN)
    vm.sh("session logout")
    for _ in range(30):                                     # a log out that is still closing refuses for a moment
        if not vm.sh("session login %s -n" % ADMIN)[0]:
            break
        time.sleep(1)
    time.sleep(3)
    note(ADMIN in vm.sh("session")[1], "setup: an administrator with a password is signed in", vm.sh("session")[1])



def checks(vm):
    administrator(vm)
    st, out = with_dialog(vm, "pkg repo add /data/site", "", "1-add-dialog")
    note(st != 0 and "did not approve" in out and "no repositories" in vm.sh("pkg repo")[1],
         "cancelled dialog: nothing is added", out)
    note("Not checked by MeoOS" in out and re.search(r"key\s+[0-9a-f]{32}", out) is not None,
         "owner, address and fingerprint are shown before", out)
    st, out = with_dialog(vm, "pkg repo add /data/site", "wrongpass1", "2-wrong-password", wrong=True)
    note(st != 0 and "no repositories" in vm.sh("pkg repo")[1], "a wrong password adds nothing", out)
    st, out = with_dialog(vm, "pkg repo add /data/site", PASSWORD, "3-add")
    note(st == 0 and "added" in out, "an administrator's password adds it", out)
    st, out = vm.sh("pkg repo; ls -la /data /data/repos; pkg search")
    note("Example" in out and "tool" in out and re.search(r"drwx------.*repos", out) is not None,
         "it is listed, its packages found, the records are root's alone", out)
    refused(vm, "pkg repo add /data/site", "added already", "the same repository twice")
    refused(vm, "pkg repo add /data/reserved", "belongs to the system", "a repository named MeoOS")
    refused(vm, "pkg repo add /data/posing", "a name of the system", "an app titled as one of the system's")

    refused(vm, "pkg install /data/inbox/tool.c3pkg", "signature", "a repository's signer is good for nothing but its repository")
    st, out = vm.sh("pkg install tool; pkg info tool; cat /data/apps/tool/pkg.info", 60)
    note("installed tool" in out and "(third party)" in out and re.search(r"repo=[0-9a-f]{32}", out) is not None
         and "vendor=0" in out, "install from the repository: third party, its source recorded", out)
    refused(vm, "pkg install meo-x", "publisher", "a meo- id from a repository")
    refused(vm, "pkg install lara", "publisher", "a reserved id from a repository")
    refused(vm, "pkg install somelib", "shared library", "a library from a repository")
    refused(vm, "pkg install other", "signature", "a key the system trusts is not the repository's signer")
    must(vm, "pkg install /data/inbox/hello-pkg.c3pkg")
    refused(vm, "pkg install hello-pkg", "another source", "an app installed from a file is not taken over")
    must(vm, "echo damage >> /data/site/lara.c3pkg")
    refused(vm, "pkg install lara", "not the one the list names", "a file that is not the listed one")

    replace_site(vm, "old")
    refused(vm, "pkg refresh", "older", "an older list")
    replace_site(vm, "stolen")
    refused(vm, "pkg refresh", "key changed", "a list signed with another key")
    refused(vm, "pkg install tool", "key changed", "a changed key stops installs too")
    replace_site(vm, "v2")
    st, out = vm.sh("pkg refresh && pkg install tool && pkg list", 60)
    note(st == 0 and re.search(r"tool\s+2\.0\.0", out) is not None, "a newer list, and the app is updated from it", out)
    replace_site(vm, "signers")
    st, out = with_dialog(vm, "pkg refresh", "", "4-new-signers-cancelled")
    note(st != 0 and "signers changed" in out, "new signers without an administrator are not taken", out)
    st, out = with_dialog(vm, "pkg refresh", PASSWORD, "5-new-signers")
    note(st == 0, "and with one they are", out)
    refused(vm, "pkg install tool", "publisher", "a new signer may not update what another signed")

    st, out = with_dialog(vm, "pkg repo add /data/second", PASSWORD, "6-add-second")
    note(st == 0, "a second repository", out)
    refused(vm, "pkg install tool Second", "another source", "another repository cannot take over an app")

    st, out = with_dialog(vm, "pkg repo remove Example", PASSWORD, "7-remove")
    note(st == 0 and "tool" in vm.sh("pkg list")[1] and "Example" not in vm.sh("pkg repo")[1],
         "removing a repository keeps its apps", out)
    replace_site(vm, "old")
    st, out = with_dialog(vm, "pkg repo add /data/site", PASSWORD, "8-add-older")
    note(st != 0 and "not accepted" in out and "Example" not in vm.sh("pkg repo")[1],
         "after removal an older list is still refused", out)
    st, out = with_dialog(vm, "pkg repo add /data/liar", PASSWORD, "9-add-liar")
    note(st == 0, "setup: a repository whose list lies", out)
    refused(vm, "pkg install innocent", "may not do this", "a file that holds another app than the one asked for")
    note("tool" in vm.sh("pkg list")[1] and "innocent" not in vm.sh("pkg list")[1], "and nothing was installed")

    st, out = with_dialog(vm, "pkg repo add /data/moving", PASSWORD, "10-add-mover")
    note(st == 0, "a repository that announces its next key", out)
    must(vm, "pkg install mover")
    must(vm, "rm /data/moving/*; cp /data/turn2/* /data/moving/")
    out = vm.sh("pkg refresh", 60)[1]
    note("Mover: up to date" in out, "the announced key is taken", out)
    st, out = with_dialog(vm, "pkg repo remove Mover", PASSWORD, "11-remove-mover")
    must(vm, "rm /data/moving/*; cp /data/turn0/* /data/moving/")
    st, out = with_dialog(vm, "pkg repo add /data/moving", PASSWORD, "12-add-mover-old")
    note(st != 0 and "not accepted" in out, "after a change of key and a removal, an older serial is still refused", out)
    must(vm, "rm /data/moving/*; cp /data/turn2/* /data/moving/")
    st, out = with_dialog(vm, "pkg repo add /data/moving", PASSWORD, "13-add-mover-again")
    note(st == 0, "it is added again with its new key", out)
    st, out = vm.sh("pkg install mover Mover; pkg list", 60)
    note(re.search(r"mover\s+2\.0\.0", out) is not None, "and its app is still its own: the update goes through", out)

    st, out = vm.sh("su %s -c 'ls /data/repos'" % ADMIN)
    note(st != 0, "a user cannot look into the records", out)


def main():
    shutil.rmtree(q.OUT, ignore_errors=True)
    os.makedirs(q.OUT)
    subprocess.check_call([q.SENFS, "mkfs", q.DISK, "--create", "128M"], stdout=subprocess.DEVNULL)
    fill_disk()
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
