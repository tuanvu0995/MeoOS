#!/usr/bin/env python3
"""Shared libraries and dependencies (docs/packages/packages.md, "Dependencies") on QEMU: install an app with the library it
needs, updates, removal, and power cuts in the middle of an install of two packages.

    make BUILD=build-arm64 pkg APP=hello-pkg && make -C senfs tool
    python3 tools/c3pkg/deps_test.py build-arm64 [output dir] [--big MB]

--big instead installs a library of that size with 2865 files, as the web engine has, and reports the times. The
packages are made here from the sample's program; uses the machinery of qemu_test.py."""
import os, re, shutil, subprocess, sys, time

BIG = 0
if "--big" in sys.argv:
    i = sys.argv.index("--big")
    BIG = int(sys.argv[i + 1])
    del sys.argv[i:i + 2]
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import qemu_test as q  # noqa: E402

c3pkg, note, must, INBOX = q.c3pkg, q.note, q.must, q.INBOX
NOT_THERE, NEEDED = "a library it needs is not available", "needs this library"


def key(name):
    return c3pkg.load_seed(os.path.join(q.BUILD, "keys", name))


def library(version, abi, seed, extra=(), ident="webkit"):
    elf = sample()
    conf = {"id": ident, "name": "Web Engine", "version": version}
    files = [("app.deps", b"library %d\n" % abi), ("lib/engine.so", b"engine %s\n" % version.encode()),
             ("libexec/WebProcess", elf)] + list(extra)
    return c3pkg.pack(conf, files, seed)


def app(version, needs, seed, ident="lara"):
    """needs: lines of app.deps, such as "webkit 3" or "webkit 3 2.0.0"."""
    conf = {"id": ident, "name": ident.title(), "version": version}
    if ident == "lara":                                             # the id is the vendor's
        seed = key("pkg-test-vendor.key")
    return c3pkg.pack(conf, [("app.deps", "".join("depends %s\n" % n for n in needs).encode()), ("app.elf", sample())], seed)


def sample():
    path = os.path.join(q.BUILD, "pkgs/target/aarch64-unknown-none-softfloat/release/hello-pkg")
    return open(path, "rb").read()


def put(path, data):
    """Store data as path on the disk image; the machine must not be running."""
    host = os.path.join(q.OUT, "put.tmp")
    open(host, "wb").write(data)
    subprocess.check_call([q.SENFS, "put", "--parents", q.DISK, host, path], stdout=subprocess.DEVNULL)
    os.unlink(host)


def installed(vm):
    """{id: version} of the installed packages."""
    return dict(re.findall(r"^([a-z0-9-]+)\s+(\d+\.\d+\.\d+)\s+\d+", vm.sh("pkg list")[1], re.M))


def leftovers(vm):
    return re.findall(r"\.(?:old|staging|trash)-[a-z0-9-]+|\.pair(?:\.tmp)?", vm.sh("ls -a /data/apps")[1])


def is_state(vm, want, what):
    got = installed(vm)
    note(got == want and not leftovers(vm), what, "" if got == want else "installed: %r, leftovers: %r" % (got, leftovers(vm)))


def damaged(data):
    """The package with its last byte changed, whatever that byte was."""
    return data[:-1] + bytes([data[-1] ^ 1])


def refused(vm, cmd, why, want, what):
    st, out = vm.sh(cmd, 120)
    note(st != 0 and why in out and installed(vm) == want and not leftovers(vm), what, out)


# Folders of packages on the disk: each holds what its test installs, the library's file beside the app's
def fill_disk():
    vendor, other = key("pkg-test-vendor.key"), key("pkg-test.key")
    new = [("lib/new.so", b"more\n")]
    sets = {
        "alone": {"lara": app("1.0.0", ["webkit 3"], other)},
        "v1": {"lara": app("1.0.0", ["webkit 3"], other), "webkit": library("2.0.0", 3, vendor)},
        "wrongabi": {"lara": app("1.0.0", ["webkit 3"], other), "webkit": library("2.0.0", 4, vendor)},
        "tooold": {"lara": app("1.0.0", ["webkit 3 2.5.0"], other), "webkit": library("2.0.0", 3, vendor)},
        "forged": {"lara": app("1.0.0", ["webkit 3"], other), "webkit": library("2.0.0", 3, other)},
        "damaged": {"lara": app("1.0.0", ["webkit 3"], other),
                    "webkit": damaged(library("2.0.0", 3, vendor))},
        "same": {"webkit": library("2.1.0", 3, vendor, new)},
        "older": {"webkit": library("1.9.0", 3, vendor)},
        "v2": {"lara": app("2.0.0", ["webkit 4"], other), "webkit": library("3.0.0", 4, vendor, new)},
        "nextabi": {"webkit": library("3.0.0", 4, vendor)},
        "min": {"lara": app("1.1.0", ["webkit 3 2.1.0"], other), "webkit": library("2.1.0", 3, vendor, new)},
        "second": {"two": app("1.0.0", ["webkit 3"], other, "two")},
    }
    for folder, files in sets.items():
        for name, data in files.items():
            put("%s/%s/%s.c3pkg" % (INBOX, folder, name), data)
    big = [("lib/big%d.bin" % i, os.urandom(1 << 20)) for i in range(12)]
    for n, abi in ((1, 3), (2, 4)):
        put("%s/big%d/webkit.c3pkg" % (INBOX, n), library("%d.0.0" % n, abi, vendor, big))
        put("%s/big%d/lara.c3pkg" % (INBOX, n), app("%d.0.0" % n, ["webkit %d" % abi], other))


def install(folder, name="lara", flags=""):
    return "pkg install %s%s/%s/%s.c3pkg" % (flags, INBOX, folder, name)


def rules(vm):
    refused(vm, install("alone"), NOT_THERE, {}, "without the library's file the app is refused")
    for folder, what in (("wrongabi", "another ABI"), ("tooold", "below the lowest version"),
                         ("forged", "not signed by the vendor"), ("damaged", "damaged")):
        st, out = vm.sh(install(folder), 120)
        note(st != 0 and installed(vm) == {} and not leftovers(vm), "a library file %s: nothing is installed" % what, out)
    st, out = vm.sh(install("forged", "webkit"), 120)
    note(st != 0 and installed(vm) == {}, "the id webkit is the vendor's", out)

    st, out = vm.sh(install("v1"), 120)
    note(st == 0 and re.search(r"lara needs webkit 2\.0\.0: \d+ MB, \d+ MB with the app", out) is not None,
         "the app is installed with the library beside it, sizes shown", out)
    both = {"lara": "1.0.0", "webkit": "2.0.0"}
    is_state(vm, both, "both are installed")
    st, out = vm.sh("pkg list; pkg info lara; pkg info webkit; cat /data/apps/lara/pkg.info /data/apps/webkit/pkg.info")
    note("(library)" in out and re.search(r"library\s+webkit", out) is not None and "used by: lara" in out
         and "dep=webkit 3 0" in out and "library=3" in out and "auto=1" in out, "what is recorded and shown", out)
    st, out = vm.sh("webkit")
    note(st == 127, "a library is no command", out)
    refused(vm, "pkg remove webkit", NEEDED, both, "a library in use is not removed")
    st, out = vm.sh("pkg remove webkit")
    note("is needed by: Lara (lara)" in out, "by name", out)
    refused(vm, "pkg remove webkit --purge", NEEDED, both, "nor with --purge")

    st, out = vm.sh(install("same", "webkit"), 120)
    note(st == 0, "the library is updated, same ABI", out)
    both["webkit"] = "2.1.0"
    is_state(vm, both, "the app still has it")
    refused(vm, install("nextabi", "webkit"), NEEDED, both, "another ABI is refused while the app needs the old one")
    st, out = vm.sh(install("nextabi", "webkit"), 120)
    note("needed by: Lara (lara)" in out, "and the refusal names the app", out)
    refused(vm, install("older", "webkit"), "newer version", both, "an older library is refused")
    st, out = vm.sh(install("older", "webkit", "--force "), 120)
    note(st == 0, "and allowed with --force while no app needs more", out)
    st, out = vm.sh(install("min"), 120)
    note(st == 0, "an app update that needs a newer library brings it", out)
    both = {"lara": "1.1.0", "webkit": "2.1.0"}
    is_state(vm, both, "both are updated")
    refused(vm, install("older", "webkit", "--force "), NEEDED, both, "below the app's lowest version even --force is refused")
    st, out = vm.sh(install("v2"), 120)
    note(st == 0, "app and library change the ABI together", out)
    both = {"lara": "2.0.0", "webkit": "3.0.0"}
    is_state(vm, both, "both have the new ABI")

    st, out = vm.sh("pkg remove lara", 120)
    note(st == 0, "the app is removed", out)
    is_state(vm, {}, "and the library that came with it")

    must(vm, install("v1", "webkit"), 120)
    must(vm, install("v1"), 120)
    st, out = vm.sh(install("second", "two"), 120)
    note(st == 0, "a second app uses the library that is there", out)
    must(vm, "pkg remove two")
    must(vm, "pkg remove lara")
    is_state(vm, {"webkit": "2.0.0"}, "a library installed by name stays")
    st, out = vm.sh("pkg remove webkit")
    note(st == 0 and installed(vm) == {}, "and can be removed when unused", out)
    must(vm, install("v1"), 120)
    must(vm, install("second", "two"), 120)
    must(vm, "pkg remove lara")
    is_state(vm, {"two": "1.0.0", "webkit": "2.0.0"}, "a library that came along stays while another app needs it")
    must(vm, "pkg remove two")
    is_state(vm, {}, "and goes with the last")


def boot_again(vm):
    must(vm, "sync")
    vm.kill()
    return vm.boot()


def half_done(vm):
    """The states of /data/apps a cut can leave between the steps of an install of two, made by hand."""
    for renamed in ((), ("old webkit",), ("old webkit", "new webkit"), ("old webkit", "new webkit", "old lara")):
        must(vm, install("v1"), 120)
        for ident, ver in (("webkit", "9.0.0"), ("lara", "9.0.0")):
            d = "/data/apps/.staging-%s" % ident
            must(vm, "mkdir %s; cp /data/apps/%s/pkg.info %s/pkg.info; cp /data/apps/%s/app.deps %s/app.deps" % (d, ident, d, ident, d))
            must(vm, "echo version=%s >> %s/pkg.info" % (ver, d))          # the last line of a key counts
        must(vm, "echo webkit > /data/apps/.pair; echo lara >> /data/apps/.pair")
        for step in renamed:
            which, ident = step.split()
            src, dst = ("", ".old-") if which == "old" else (".staging-", "")
            must(vm, "mv /data/apps/%s%s /data/apps/%s%s" % (src, ident, dst, ident))
        log = boot_again(vm)
        got = installed(vm)
        note(got == {"lara": "9.0.0", "webkit": "9.0.0"} and not leftovers(vm) and "with its library" in log,
             "cut after %d renames: the boot finishes both" % len(renamed), "%r %r" % (got, leftovers(vm)))
        must(vm, "pkg remove lara")
    # without .pair nothing was promised: a cut while unpacking leaves the old versions
    must(vm, install("v1"), 120)
    must(vm, "mkdir /data/apps/.staging-webkit /data/apps/.staging-lara")
    boot_again(vm)
    is_state(vm, {"lara": "1.0.0", "webkit": "2.0.0"}, "cut before the record of the two: the old versions")
    must(vm, "pkg remove lara")


def power_cuts(vm):
    """Real cuts at several moments of a first install and of an update of two."""
    old, new = {"lara": "1.0.0", "webkit": "1.0.0"}, {"lara": "2.0.0", "webkit": "2.0.0"}
    t0 = time.time()
    must(vm, install("big1"), 300)
    took = time.time() - t0
    must(vm, "pkg remove lara")
    print("      a 12 MB library with its app installs in %.1f s" % took)
    for before, after, folder, fractions in (({}, old, "big1", (0.3, 0.8, 0.95)), (old, new, "big2", (0.4, 0.85, 0.97))):
        for frac in fractions:
            vm.sh("pkg remove lara")
            if before:
                must(vm, install("big1"), 300)
            log, said = q.power_cut(vm, install(folder), took * frac)
            got = installed(vm)
            note(got in (before, after) and not leftovers(vm),
                 "power cut at %d%% of %s: %s" % (frac * 100, "an update of both" if before else "an install of both",
                                                  "the new versions" if got == after else "as before"),
                 "" if got in (before, after) else "%r %r\n%s" % (got, leftovers(vm), log[-600:]))
    vm.sh("pkg remove lara")


def screenshots(vm):
    vm.sh("software %s/v1/lara.c3pkg &" % INBOX)
    time.sleep(6)
    vm.shot("software-asks-with-library")
    vm.click(479, 345)                                          # Install, in the taller question
    for _ in range(60):
        if "lara" in installed(vm):
            break
        time.sleep(1)
    time.sleep(2)
    vm.shot("software-list-with-library")
    note("webkit" in installed(vm), "Software installs the app with its library (see the screenshots)")
    for pid in re.findall(r"^\s*(\d+)\s.*\ssoftware\s", vm.sh("cat /proc/procs")[1], re.M):
        vm.sh("kill %s" % pid)
    must(vm, "pkg remove lara")


def no_space(vm):
    free = q_free(vm)
    vm.sh("dd if=/dev/zero of=/data/filler bs=64K count=%d" % max(0, (free - 3 * 1024) // 64), 600)
    st, out = vm.sh(install("big1"), 300)
    note(st != 0 and "not enough free disk space" in out and re.search(r"\d+ MB of free disk space are needed, \d+ MB are free", out) is not None
         and installed(vm) == {} and not leftovers(vm), "a full disk is refused before anything is written, with the figures", out)
    must(vm, "rm /data/filler")


def q_free(vm):
    """Free KB of the data disk."""
    out = vm.sh("df /")[1]
    return int(out.split("\n")[1].split()[3])


def big():
    vendor, other = key("pkg-test-vendor.key"), key("pkg-test.key")
    size = (BIG << 20) // 2862
    block = os.urandom(size)
    files = [("lib/f%04d" % i, block[i:] + block[:i]) for i in range(2862)]
    t = time.time()
    lib = library("1.0.0", 3, vendor, files)
    print("library: %d bytes, packed in %.0f s" % (len(lib), time.time() - t))
    for name, data in (("webkit", lib), ("lara", app("1.0.0", ["webkit 3"], other))):
        host = os.path.join(q.OUT, name + ".c3pkg")
        open(host, "wb").write(data)
        t = time.time()
        subprocess.check_call([q.SENFS, "put", "--parents", q.DISK, host, "%s/%s.c3pkg" % (INBOX, name)], stdout=subprocess.DEVNULL)
        print("senfs put %s.c3pkg: %.1f s" % (name, time.time() - t))
        os.unlink(host)
    vm = q.Vm()
    try:
        vm.boot()
        t = time.time()
        st, out = vm.sh("pkg install %s/lara.c3pkg" % INBOX, 3600)
        note(st == 0 and installed(vm) == {"lara": "1.0.0", "webkit": "1.0.0"},
             "a %d MB library of 2865 files installs with its app, in %.0f s" % (BIG, time.time() - t), out)
        t = time.time()
        st, out = vm.sh("pkg remove lara", 900)
        note(st == 0 and installed(vm) == {}, "and is removed with it, in %.0f s" % (time.time() - t), out)
    finally:
        vm.kill()
        shutil.rmtree(vm.dir, ignore_errors=True)


def main():
    shutil.rmtree(q.OUT, ignore_errors=True)
    os.makedirs(q.OUT)
    subprocess.check_call([q.SENFS, "mkfs", q.DISK, "--create", "4096M" if BIG else "256M"], stdout=subprocess.DEVNULL)
    if BIG:
        big()
    else:
        fill_disk()
        vm = q.Vm()
        try:
            vm.boot()
            rules(vm)
            screenshots(vm)
            no_space(vm)
            half_done(vm)
            power_cuts(vm)
        finally:
            vm.kill()
            shutil.rmtree(vm.dir, ignore_errors=True)
    os.unlink(q.DISK)
    print("\n%d checks, %d failed" % (len(q.results), q.results.count(False)))
    sys.exit(1 if False in q.results else 0)


if __name__ == "__main__":
    main()
