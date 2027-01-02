#!/usr/bin/env python3
"""The codec add-on (docs/packages/codecs.md) on QEMU, end to end, with the real files: Video's way of asking for them,
the download from snapshot.debian.org inside the guest, the administrator's password, what is installed, Debian's
own loader over it, GStreamer's plugin being added only where the browser's engine is installed (its package is
stood in for by the one file the kernel looks at), the refusal of a changed file, and removal. With a network; about
80 MiB are downloaded. ARCH picks the machine and its lists, amd64 or arm64 (the default).

    ARCH=amd64 python3 tools/codecs-test.py <build dir> [output dir]        (needs: make -C senfs tool)

Screenshots go to the output directory."""
import os, shutil, subprocess, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "c3pkg"))
import repo_qemu_test as r  # noqa: E402

q, note, must = r.q, r.note, r.must
ROOT = "/data/codecs/ffmpeg63"
TRY = "/lib/try"                           # where a loose program may read libraries, as tools/glibc-test.py has them
CODECS_ARCH = "amd64" if os.environ.get("ARCH") == "amd64" else "arm64"
LOADER = {"amd64": "ld-linux-x86-64.so.2", "arm64": "ld-linux-aarch64.so.1"}[CODECS_ARCH]
LIST = os.path.join(HERE, "..", "codecs", "ffmpeg63-%s.list" % CODECS_ARCH)
GST_LIST = os.path.join(HERE, "..", "codecs", "gstlibav-%s.list" % CODECS_ARCH)
ENGINE = "/data/apps/webkit"
ASK = "software --codecs 'Harbour at dawn'"


def listed(path=LIST):
    version, names = "", []
    for line in open(path):
        w = line.split()
        if w[0] == "version":
            version = w[1]
        if w[0] == "file":
            names.append(w[1])
    return version, names


def run_software(vm):
    """Start the install window as Video does; returns where its output starts."""
    p = vm.pos()
    vm.ser.sendall((ASK + '; echo @@"$?"@@\r').encode())
    time.sleep(8)
    return p


def status(vm, p, seconds):
    try:
        return int(vm.expect(r"@@(\d+)@@\r?\n", seconds, p).group(1))
    finally:
        time.sleep(1)


def as_user(vm):
    p = vm.pos()
    vm.ser.sendall(("su %s\r" % r.ADMIN).encode())
    vm.expect(r"[#$] ", 10, p)


def as_root(vm):
    p = vm.pos()
    vm.ser.sendall(b"exit\r")
    vm.expect(r"# ", 10, p)


def loader(folder):
    """What Debian's loader in `folder` finds for libavcodec there."""
    return "%s/%s --library-path %s --list %s/libavcodec.so.63" % (folder, LOADER, folder, folder)


def ask_and_install(vm):
    as_user(vm)
    vm.sh("software &")                                     # the window of the codecs is its own beside it
    time.sleep(6)
    p = run_software(vm)
    vm.shot("1-ask")
    r.type_text(vm, ["esc"])
    note(status(vm, p, 30) == 1, "cancel: software --codecs ends with status 1, also while Software is open")

    p = run_software(vm)
    r.type_text(vm, ["ret"])                                # Install has the focus
    note(r.wait_for(lambda: r.dimmed(vm)), "Install asks for an administrator")
    time.sleep(1)
    vm.shot("2-administrator")
    r.type_text(vm, ["esc"])
    time.sleep(4)
    vm.shot("3-after-cancel")
    r.type_text(vm, ["ret"])
    r.wait_for(lambda: r.dimmed(vm))
    time.sleep(1)
    r.type_text(vm, list(r.PASSWORD) + ["ret"])
    time.sleep(8)
    vm.shot("4-downloading")
    started = time.time()
    code = status(vm, p, 1500)
    note(code == 0, "with the password it downloads and installs, status 0 (%.0f s)" % (time.time() - started))
    vm.shot("5-installed")
    p = run_software(vm)
    note(status(vm, p, 30) == 0, "installed already: status 0 at once")
    as_root(vm)


def installed_files(vm, version, names):
    out = vm.sh("cat %s/version; ls %s/lib" % (ROOT, ROOT))[1]
    missing = [n for n in names if n not in out.split()]
    note(version in out and not missing, "the version and every library of the list", "%r %s" % (missing, out))
    out = vm.sh("ls -la %s/lib" % ROOT)[1]
    rows = [line.split() for line in out.splitlines() if ".so" in line]
    beside = vm.sh("ls -a /data/codecs")[1]
    note(len(rows) == len(names) and all("root" in w for w in rows) and ".staging" not in beside and ".old" not in beside,
         "root's, and nothing left beside the folder", out[:600] + beside)
    # every app may read the codec libraries (docs/security/sandbox-design.md, "The codec folder")
    st, out = vm.sh(loader(ROOT + "/lib"), 120)
    note(st == 0 and "not found" not in out, "a program without the files right reads the libraries", out)
    # the same files in a folder of their own, from which the refusal is tried below
    must(vm, "mkdir -p /lib; mkdir %s" % TRY)
    for n in names:                                         # one at a time: a line of them all is too long
        must(vm, "cp %s/lib/%s %s/" % (ROOT, n, TRY))
    st, out = vm.sh(loader(TRY), 120)
    note(st == 0 and "not found" not in out and "libavutil.so.61 => %s/" % TRY in out,
         "Debian's loader finds everything libavcodec needs among the installed files", out)


def add_plugin(vm, version, names):
    """The engine arrives after the codecs: the plugin's part is offered and fetched, and only that."""
    gst_version, gst_names = listed(GST_LIST)
    both = "%s+%s" % (version, gst_version)
    out = vm.sh("pkg codecs")[1]
    note("offered:   %s\n" % both not in out.replace("\r", ""), "without webkit the plugin is not offered", out)
    must(vm, "mkdir -p %s; echo stand-in > %s/pkg.info" % (ENGINE, ENGINE))
    out = vm.sh("pkg codecs")[1]
    note(both in out and "installed: %s" % version in out, "with webkit the plugin is offered", out)
    as_user(vm)
    p = run_software(vm)
    r.type_text(vm, ["ret"])
    r.wait_for(lambda: r.dimmed(vm))
    time.sleep(1)
    r.type_text(vm, list(r.PASSWORD) + ["ret"])
    time.sleep(8)
    vm.shot("7-plugin-downloading")                        # its total is the plugin's part alone
    started = time.time()
    code = status(vm, p, 1500)
    note(code == 0, "the plugin's part installs, status 0 (%.0f s)" % (time.time() - started))
    as_root(vm)
    out = vm.sh("cat %s/version; ls %s/lib" % (ROOT, ROOT))[1]
    missing = [n for n in names + gst_names if n not in out.split()]
    note(both in out and not missing, "the version and every library of both lists", "%r %s" % (missing, out))
    st, out = vm.sh("rm %s/pkg.info; rmdir %s; pkg codecs" % (ENGINE, ENGINE))
    note("installed: %s" % both in out and "offered:   %s" % both in out,
         "webkit removed: the install stays current", out)


def remove_and_refuse(vm, version):
    as_user(vm)
    vm.sh("software &")
    time.sleep(6)
    vm.shot("6-software-installed")
    st, out = vm.sh("pkg codecs remove")
    note(st != 0, "a user's shell cannot remove it", out)
    as_root(vm)

    st, out = vm.sh("pkg codecs remove")
    left = vm.sh("ls -a /data/codecs")[1]
    note(st == 0 and "installed: no" in out and "ffmpeg63" not in left, "root removes it and the folder is gone",
         out + left)
    must(vm, "cp %s/libogg.so.0 /tmp/libogg.keep" % TRY)
    must(vm, "echo changed >> %s/libogg.so.0" % TRY)
    st, out = vm.sh("pkg codecs install %s" % TRY, 600)
    left = vm.sh("ls -a /data/codecs")[1]
    note(st != 0 and "not the one listed" in out and "ffmpeg63" not in left,
         "one changed file: the whole install is refused and leaves nothing", out + left)
    must(vm, "cp /tmp/libogg.keep %s/libogg.so.0" % TRY)
    st, out = vm.sh("pkg codecs install %s" % TRY, 600)
    note(st == 0 and "installed: %s" % version in out, "the right files install from a folder", out)


def checks(vm):
    version, names = listed()
    r.administrator(vm)
    out = vm.sh("pkg codecs")[1]
    note("installed: no" in out and version in out, "nothing installed, the list's version offered", out)
    ask_and_install(vm)
    installed_files(vm, version, names)
    add_plugin(vm, version, names)
    remove_and_refuse(vm, version)


def main():
    shutil.rmtree(q.OUT, ignore_errors=True)
    os.makedirs(q.OUT)
    subprocess.check_call([q.SENFS, "mkfs", q.DISK, "--create", "2048M"], stdout=subprocess.DEVNULL)
    vm = q.Vm()
    vm.more = list(q.ARCH.NET_ARGS)
    try:
        vm.boot()
        checks(vm)
    finally:
        vm.kill()
        shutil.rmtree(vm.dir, ignore_errors=True)
        if os.path.exists(q.DISK):
            os.unlink(q.DISK)
    print("\n%d checks, %d failed" % (len(q.results), q.results.count(False)))
    sys.exit(1 if False in q.results else 0)


if __name__ == "__main__":
    main()
