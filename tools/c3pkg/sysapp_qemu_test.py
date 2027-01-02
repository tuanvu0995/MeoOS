#!/usr/bin/env python3
"""System app update packages on QEMU (docs/packages/packages.md, "System app updates"): what the installer refuses before it
calls the loader (a wrong key, a repository, no approval), and that nothing is left behind. The build needs SYSAPP_TEST=1, so that the editor is updated on
its own. The record in these packages is not one the loader takes; installing a real
update is tested with that work.

    make BUILD=build-arm64 SYSAPP_TEST=1 all pkg APP=hello-pkg && make -C senfs tool
    python3 tools/c3pkg/sysapp_qemu_test.py build-arm64 [output dir]

On the PC: ARCH=amd64, and a build made with SOC=qemu-pc."""
import hashlib, os, re, shutil, subprocess, sys, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import qemu_test as q  # noqa: E402
import repo_qemu_test as r  # noqa: E402

c3pkg, note, INBOX = q.c3pkg, q.note, q.INBOX


# Update in Software's question about a system app update: two rows (source, version) above it, not three
ASK_UPDATE = (q.ASK_INSTALL[0], q.ASK_INSTALL[1] - 22)


def key(name):
    return c3pkg.load_seed(os.path.join(q.BUILD, "keys", name))


def update(ident, seed):
    """An update of the program `ident`, with the sample as its app.elf and a record of the right shape."""
    elf = open(os.path.join(q.BUILD, q.SAMPLE_ELF), "rb").read()
    conf = {"id": ident, "name": ident.title(), "version": "9.0.0"}
    head = c3pkg.RECORD_HEAD.pack(c3pkg.RECORD_MAGIC, 1, c3pkg.RECORD_HEAD.size, 1, c3pkg.parse_version("9.0.0"),
                                  c3pkg.ARCHS[q.PKG_ARCH][0], 0, len(elf), ident.encode(), b"")
    return c3pkg.system_package(conf, elf, head + bytes(32 + c3pkg.SIG_LEN), seed, q.PKG_ARCH)


def fill_disk():
    vendor, third = key("pkg-test-vendor.key"), key("pkg-test.key")
    good = update("editor", vendor)
    q.put("editor.c3pkg", good)
    q.put("third.c3pkg", update("editor", third))
    q.put("nosuch.c3pkg", update("no-such-program", vendor))
    q.put("damaged.c3pkg", good[:-1] + bytes([good[-1] ^ 1]))
    repository()


def repository():
    """A repository whose list offers the update as the app "editor". c3repo.py refuses to make such a list, so it is
    made for an ordinary package of that id and then pointed at the update's file."""
    key_, signer = os.urandom(32), os.urandom(32)
    good = update("editor", key("pkg-test-vendor.key"))
    host = os.path.join(q.OUT, "repo")
    os.makedirs(host)
    path = os.path.join(host, "editor.c3pkg")
    open(path, "wb").write(good)
    try:
        r.c3repo.make_list(host, key_, "Posing", "Test Owner", 1, r.UNTIL, [r.c3sign.public_key(signer).hex()])
        note(False, "c3repo.py refuses to list a system app update")
    except SystemExit as e:
        note("system app update" in str(e), "c3repo.py refuses to list a system app update", str(e))
    elf = open(os.path.join(q.BUILD, q.SAMPLE_ELF), "rb").read()
    plain = c3pkg.pack({"id": "editor", "name": "Zed", "version": "9.0.0"}, [("app.elf", elf)], signer, q.PKG_ARCH)
    open(path, "wb").write(plain)
    listed = r.c3repo.make_list(host, key_, "Posing", "Test Owner", 1, r.UNTIL, [r.c3sign.public_key(signer).hex()])
    old = b" %d " % len(plain)
    lines = listed.split(b"\n")
    for i, line in enumerate(lines):
        if line.startswith(b"package editor "):
            word = line.split(b" ")
            word[5], word[7] = str(len(good)).encode(), hashlib.sha256(good).hexdigest().encode()
            lines[i] = b" ".join(word)
    listed = b"\n".join(lines)
    r.put("/data/posing/editor.c3pkg", good)
    r.put("/data/posing/repo.list", listed)
    r.put("/data/posing/repo.list.sig", r.c3repo.sign_list(key_, listed))


def left(vm):
    """Anything an install has left on the data partition?"""
    out = vm.sh("ls -a /data/system /data/apps")[1]
    return ".sysapp-" in out or "editor" in out


def checks(vm):
    out = vm.sh("pkg info clock")[1]
    note(re.search(r"name\s+Clock", out) is not None and re.search(r"version\s+1\.0\.0", out) is not None,
         "a system app that is updated on its own has its name and the version an update is compared with", out)
    st, out = vm.sh("pkg verify %s/editor.c3pkg" % INBOX, 120)
    note(st == 0 and "valid: editor 9.0.0" in out and not left(vm), "a system app update of the vendor verifies", out)
    for name, why, what in (("third", "not signed by the app's publisher", "one signed by a third party"),
                            ("nosuch", "app id not allowed", "one for a program the image does not have"),
                            ("damaged", "signature check failed", "a damaged one")):
        st, out = vm.sh("pkg install %s/%s.c3pkg" % (INBOX, name), 120)
        note(st != 0 and why in out and not left(vm), "refused: %s" % what, out)
    st, out = vm.sh("pkg install %s/editor.c3pkg" % INBOX, 120)
    note(st != 0 and not left(vm), "a record the loader does not take: nothing is left behind", out)
    st, out = vm.sh("pkg list")
    note("editor" not in out, "no installed app came of it", out)
    st, out = vm.sh("pkg revert editor")
    note(st != 0, "there is no copy to go back to", out)

    r.administrator(vm)
    st, out = r.with_dialog(vm, "pkg repo add /data/posing", r.PASSWORD, "sysapp-add-repository")
    note(st == 0, "the repository that offers it is added", out)
    st, out = vm.sh("pkg install editor", 120)
    note(st != 0 and "installed from another source" in out and not left(vm), "refused: from a repository", out)

    # no approval: an ordinary user on the console, and in Software the administrator's window cancelled
    p = vm.pos()
    vm.ser.sendall(("su %s\r" % r.ADMIN).encode())
    vm.expect(r"[#$] ", 10, p)
    st, out = vm.sh("pkg install %s/editor.c3pkg" % INBOX, 120)
    note(st != 0, "refused: an ordinary user without approval, on the console", out)
    vm.sh("software %s/editor.c3pkg &" % INBOX)
    time.sleep(8)
    vm.shot("sysapp-ask-install")
    vm.click(*ASK_UPDATE)
    asked = r.wait_for(lambda: r.dimmed(vm), 60)
    time.sleep(1)
    vm.shot("sysapp-ask-approval")
    r.type_text(vm, ["esc"])
    time.sleep(4)
    vm.shot("sysapp-not-approved")
    p = vm.pos()
    vm.ser.sendall(b"exit\r")
    vm.expect(r"# ", 10, p)
    note(asked and not left(vm), "Software asks an administrator, and without approval nothing is installed")


def main():
    shutil.rmtree(q.OUT, ignore_errors=True)
    os.makedirs(q.OUT)
    subprocess.check_call([q.SENFS, "mkfs", q.DISK, "--create", "256M"], stdout=subprocess.DEVNULL)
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
