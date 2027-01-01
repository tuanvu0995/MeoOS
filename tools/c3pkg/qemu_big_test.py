#!/usr/bin/env python3
"""A large package on QEMU: install, run, upgrade, power cuts, a full disk and removal of an app of 250 MB and
2000 files, with the time and the disk requests of each step. The test data is generated on every run.

    make BUILD=build-arm64 && make BUILD=build-arm64 pkg APP=hello-pkg && make -C senfs tool
    python3 tools/c3pkg/qemu_big_test.py build-arm64 [output dir]

MB=<n> and FILES=<n> change the size. It needs about 2 GB of free space on the host (the disk image is sparse) and
runs one QEMU with its own disk image and sockets, stopped when the test ends."""
import os, shutil, subprocess, sys, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import qemu_test as q  # noqa: E402  (the machine, and the build and output directories from the command line)
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'sdk', 'tools'))   # the SDK's tools
import c3pkg  # noqa: E402

OUT = sys.argv[2] if len(sys.argv) > 2 else os.path.join(q.BUILD, "pkgtest-big")
q.OUT, q.DISK = OUT, os.path.join(OUT, "disk.img")
MB, FILES = int(os.environ.get("MB", 250)), int(os.environ.get("FILES", 2000))
APP = "/data/apps/big-app"


def package(elf, seed, version, mb, nfiles, app="big-app"):
    """app.elf, one helper and nfiles - 2 resource files in folders, about mb MB of random bytes in all."""
    each = max(1, mb * 1000000 // (nfiles - 2))
    files = [("app.elf", elf), ("libexec/helper", elf)]
    block = os.urandom(each)                                    # one block, varied per file: fast to make
    for i in range(nfiles - 2):
        tag = ("%s %d %s\n" % (app, i, version)).encode()
        files.append(("share/d%02d/f%04d.bin" % (i % 40, i), (tag + block)[:each]))
    return c3pkg.pack({"id": app, "name": "Big App", "version": version}, files, seed)


def stats(vm):
    d = vm.q("query-blockstats")["return"][0]["stats"]
    return d["rd_operations"], d["wr_operations"], d["flush_operations"]


def timed(vm, cmd, what, timeout=1800):
    a, t = stats(vm), time.time()
    st, out = vm.sh(cmd, timeout)
    t, b = time.time() - t, stats(vm)
    print("      %s: %.1f s, %d reads, %d writes, %d flushes" % ((what, t) + tuple(y - x for x, y in zip(a, b))), flush=True)
    return st, out, t


def used_kb(vm):
    """Blocks in use on the data disk, as df says (after a commit)."""
    vm.sh("sync")
    out = vm.sh("df")[1]
    for line in out.splitlines():
        f = line.split()
        if f and f[-1] == "/":
            return int(f[1])
    sys.exit("no line for / in df:\n" + out)


def count_entries(vm, path):
    """Files and folders below path (the shell's find has no -type)."""
    out = vm.sh("find %s | wc -l" % path, 600)[1]
    return int(out.split()[0]) if out.split() and out.split()[0].isdigit() else -1


def version_of(vm):
    out = vm.sh("pkg list; ls -a /data/apps")[1]
    for line in out.splitlines():
        f = line.split()
        if f[:1] == ["big-app"] and len(f) > 2:
            return f[1], out
    return None, out


def main():
    shutil.rmtree(OUT, ignore_errors=True)
    os.makedirs(OUT)
    # the files and pkg.info, and the folders libexec, share and share/dNN
    entries = FILES + 1 + 2 + min(40, FILES - 2)
    seed = c3pkg.load_seed(os.path.join(q.BUILD, "keys", "pkg-test.key"))
    elf = open(os.path.join(q.BUILD, "pkgs/target/aarch64-unknown-none-softfloat/release/hello-pkg"), "rb").read()
    # two package files, the installed app and the next one, and room to spare
    subprocess.check_call([q.SENFS, "mkfs", q.DISK, "--create", "%dM" % (MB * 4 + 256)], stdout=subprocess.DEVNULL)
    for name, version in (("v1.c3pkg", "1.0.0"), ("v2.c3pkg", "2.0.0")):
        q.put(name, package(elf, seed, version, MB, FILES))

    vm = q.Vm()
    try:
        vm.boot()
        empty = used_kb(vm)

        # fill the disk until the app does not fit: three copies of the package files
        for i, name in enumerate(("v1", "v2", "v1")):
            vm.sh("cp %s/%s.c3pkg /data/fill-%d" % (q.INBOX, name, i), 1800)
        full = used_kb(vm)
        st, out, _ = timed(vm, "pkg install %s/v1.c3pkg" % q.INBOX, "refused for space", 120)
        q.note(st != 0 and "not enough free disk space" in out and "MB of free disk space" in out,
               "a package that does not fit is refused, with the sizes in the log", out)
        q.note("big-app" not in vm.sh("ls -a /data/apps")[1] and used_kb(vm) <= full + 1024, "nothing of it stays")
        vm.sh("rm /data/fill-0 /data/fill-1 /data/fill-2", 600)
        q.note(used_kb(vm) <= empty + 1024, "the copies are gone")

        st, out, t_install = timed(vm, "pkg install %s/v1.c3pkg" % q.INBOX, "install %d MB, %d files" % (MB, FILES))
        q.note(st == 0 and "installed big-app 1.0.0" in out, "install", out)
        n = count_entries(vm, APP)
        q.note(n == entries, "every file is there (%d and pkg.info, with their folders)" % FILES, "found %d of %d" % (n, entries))
        installed = used_kb(vm)
        vm.sh("big-app &")
        time.sleep(2)
        procs = vm.sh("cat /proc/procs")[1]
        q.note("big-app" in procs, "the app runs", procs)

        st, out, t_update = timed(vm, "pkg install %s/v2.c3pkg" % q.INBOX, "update")
        q.note(st == 0 and "installed big-app 2.0.0" in out and "big-app" not in vm.sh("cat /proc/procs")[1],
               "update 1.0.0 -> 2.0.0 stops the app", out)
        q.note(abs(used_kb(vm) - installed) < 4096, "the old version's space is free again")

        for frac in (0.5, 0.95):
            vm.sh("pkg install --force %s/v1.c3pkg" % q.INBOX, 1800)
            log, said = q.power_cut(vm, "pkg install %s/v2.c3pkg" % q.INBOX, t_update * frac)
            ver, out = version_of(vm)
            q.note(ver in ("1.0.0", "2.0.0") and ".staging" not in out and ".old" not in out and count_entries(vm, APP) == entries,
                   "power cut at %d%% of an update: version %s is installed, complete" % (frac * 100, ver), out)
            q.note(abs(used_kb(vm) - installed) < 4096, "and nothing else takes space")

        st, out, _ = timed(vm, "pkg remove big-app", "remove")
        q.note(st == 0 and "big-app" not in vm.sh("ls -a /data/apps")[1], "remove", out)
        q.note(used_kb(vm) <= empty + 1024, "the space is free again")

        log, said = q.power_cut(vm, "pkg install %s/v1.c3pkg" % q.INBOX, t_install * 0.6)
        ver, out = version_of(vm)
        q.note(ver is None and "big-app" not in out and "[pkg] finished with leftover" in log,
               "power cut at 60% of a first install: no trace of the app after the boot", out)
        q.note(used_kb(vm) <= empty + 1024, "and its space is free again")

        # the Software window: the check, the question, the install, each with the meter row
        vm.sh("software %s/v1.c3pkg &" % q.INBOX)
        time.sleep(3)
        vm.shot("meter-checking")
        end = time.time() + 1200
        while time.time() < end:
            w, h, rgb = vm.shot("ask-install")
            px = rgb[((q.ASK_INSTALL[1] - 7) * w + q.ASK_INSTALL[0] - 30) * 3:][:3]
            if max(px) - min(px) > 40:                              # the colored button of the question
                break
            time.sleep(2)
        vm.click(*q.ASK_INSTALL)
        time.sleep(4)
        vm.shot("meter-installing")
        while time.time() < end and version_of(vm)[0] != "1.0.0":
            time.sleep(3)
        time.sleep(3)
        vm.shot("meter-done")
        q.note(version_of(vm)[0] == "1.0.0", "Software installs it (screenshots meter-*.png)")
    finally:
        vm.kill()
        shutil.rmtree(vm.dir, ignore_errors=True)
        if os.path.exists(q.DISK):
            os.unlink(q.DISK)
    print("\n%d checks, %d failed" % (len(q.results), q.results.count(False)))
    sys.exit(1 if False in q.results else 0)


if __name__ == "__main__":
    main()
