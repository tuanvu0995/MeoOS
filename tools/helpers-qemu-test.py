#!/usr/bin/env python3
"""QEMU test of the helpers of installed apps (docs/packages/helpers.md).

usage: tools/helpers-qemu-test.py [build directory]     (default: build-arm64)

Builds a test image of its own in <build directory>-helpers-test (make TESTS=1) and packages its program
user/tests/helpertest.c twice: as the app "helpers", with that program as app.elf and as the helpers
libexec/probe and libexec/bare (the last with a manifest that asks for nothing), and as the app "other". Both are
signed with the build's test key, put on a disk image of the test and installed with "pkg install". A vendor
library with a helper, "engine", and an app that depends on it, "engine-user", show that only an app that names a
library starts its helpers (and so gets its jit). One machine
with two cores, with a screen that is not shown."""
import os
import re
import struct
import subprocess
import sys
import tempfile
import threading
import time
import hostsdk  # noqa: F401  (SDKROOT on macOS)

root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(root, "tools"))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'sdk', 'tools'))   # the SDK's tools
import c3pkg  # noqa: E402

image = os.environ.get("C3_TEST_IMAGE")      # the image of a test round (tools/test-round.py): nothing to build
build = image or (sys.argv[1] if len(sys.argv) > 1 else "build-arm64").rstrip("/") + "-helpers-test"
out_dir = build if os.path.isabs(build) else os.path.join(root, build)
kernel = [] if image else [["-C", root, "BUILD=" + build, "TESTS=1"]]
for args in kernel + [["-C", os.path.join(root, "senfs"), "tool", "BUILD=" + os.path.join(out_dir, "senfs-host")]]:
    made = subprocess.run(["nice", "make", "-j7", *args], capture_output=True, text=True)
    if made.returncode:
        sys.exit("helpers: cannot build\n" + (made.stdout + made.stderr)[-3000:])
senfs = os.path.join(out_dir, "senfs-host", "senfs")
log = os.path.join(out_dir, "helpers-test.log")
disk = os.path.join(out_dir, "disk-helpers.img")

# ---- the two packages ----
program = open(os.path.join(out_dir, "sysimg", "helpertest.elf"), "rb").read()
note = struct.pack("<III8s", 5, 16, 1, b"c3os")
assert program.count(note) == 1, "the manifest of helpertest was not found"
at = program.index(note) + len(note) + 4                    # version and size, then the requested permissions
bare = program[:at] + bytes(4) + program[at + 4:]
seed = c3pkg.load_seed(os.path.join(out_dir, "keys", "pkg-test.key"))


def package(app_id, files, key=seed, **extra):
    conf = {"id": app_id, "name": "Test " + app_id, "version": "1.0.0", **extra}
    deps = c3pkg.deps_file(conf)                            # as "c3pkg.py build" adds it
    if deps:
        files = files + [("app.deps", deps)]
    path = os.path.join(out_dir, app_id + ".c3pkg")
    with open(path, "wb") as f:
        f.write(c3pkg.pack(conf, files, key))
    subprocess.run([senfs, "put", disk, path, "/data/inbox/%s.c3pkg" % app_id, "--parents"], check=True,
                   stdout=subprocess.DEVNULL)


if os.path.exists(disk):
    os.remove(disk)                                         # the test's own image of the last run
subprocess.run([senfs, "mkfs", disk, "--create", "64M"], check=True, stdout=subprocess.DEVNULL)
package("helpers", [("app.elf", program), ("libexec/probe", program), ("libexec/bare", bare),
                    ("lib/data.txt", b"from the package\n")])
package("other", [("app.elf", program), ("libexec/probe", program), ("libexec/onlyother", program),
                  ("lib/data.txt", b"of another app\n")])
vendor = c3pkg.load_seed(os.path.join(out_dir, "keys", "pkg-test-vendor.key"))
package("engine", [("libexec/probe", program)], key=vendor, **{"shared-library": "yes", "abi": "1"})
package("engine-user", [("app.elf", program)], depends="engine:1")

# ---- the machine ----
qemu = subprocess.Popen(
    ["qemu-system-aarch64", "-M", "virt,gic-version=2", "-cpu", "cortex-a57", "-smp", os.environ.get("C3_SMP") or "2", "-m", "128M",
     "-kernel", os.path.join(out_dir, "c3os.elf"), "-device", "ramfb", "-device", "virtio-keyboard-device",
     "-device", "virtio-tablet-device", "-global", "virtio-mmio.force-legacy=false",
     "-drive", f"file={disk},if=none,format=raw,id=hd0", "-device", "virtio-blk-device,drive=hd0",
     "-device", "virtio-rng-device", "-display", "none", "-serial", "stdio", "-monitor", "none"],
    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
out = bytearray()
failed = 0


def reader():
    while True:
        data = qemu.stdout.read1(4096)
        if not data:
            break
        out.extend(data)


threading.Thread(target=reader, daemon=True).start()


def wait_for(pattern, seconds, start=0):
    end = time.time() + seconds
    while time.time() < end:
        m = re.search(pattern, out[start:].decode(errors="replace"))
        if m:
            return m
        time.sleep(0.05)
    return None


def run(cmd, seconds=30):
    """Type a command and return what it printed up to the next prompt."""
    start = len(out)
    qemu.stdin.write((cmd + "\r").encode())
    qemu.stdin.flush()
    wait_for(r"@meoos[^\n]*[#$] *$", seconds, start)
    return out[start:].decode(errors="replace").replace("\r", "")


def check(name, ok, detail=""):
    global failed
    print(("ok   " if ok else "FAIL ") + name + (("\n     " + detail.strip().replace("\n", "\n     ")) if not ok and detail else ""),
          flush=True)
    failed += 0 if ok else 1


def expect(name, cmd, *lines):
    """Run cmd; each of `lines` must be a whole line of what it printed."""
    text = run(cmd)
    have = [line.strip() for line in text.split("\n")]
    missing = [line for line in lines if line not in have]
    check(name, not missing, "missing: %s\n%s" % (missing, text))
    return text


def procs(app_id="helpers"):
    """(pid, program) of the processes of an app, from /proc/procs."""
    text = run("cat /proc/procs")
    return [(int(m.group(1)), m.group(2)) for m in
            re.finditer(r"^(\d+) .* %s (/data/apps/%s/\S+)$" % (app_id, app_id), text, re.M)]


def gone(seconds=10):
    end = time.time() + seconds
    while procs() and time.time() < end:
        time.sleep(0.5)
    return not procs()


PKG = "/data/apps/helpers"
DATA = PKG + "/lib/data.txt"
NO_PERMS, NO_FILES, NO_NET, NO_WINDOWS, NO_SPAWN = 1, 2, 4, 8, 16
DOCUMENTS, NETWORK = 0, 2

try:
    check("boot", bool(wait_for("login:", 60)))
    time.sleep(0.5)
    run("root")
    check("display", bool(wait_for(r"\[gui\] \d+x\d+ display", 30)))
    for app in ("helpers", "other", "engine-user"):          # the last one brings "engine" with it
        expect("install " + app, f"pkg install /data/inbox/{app}.c3pkg; echo RC=$?", "RC=0")
    run("mkdir /root/Documents; echo my-document > /root/Documents/doc.txt")

    # ---- the call and the identity ----
    expect("an app starts a helper of its package", "helpers spawn 0 0 probe open " + DATA,
           f"R open {DATA} 0", "R child probe 0")
    run("helpers spawn 0 0 probe sleep 8000 &")
    time.sleep(1.5)
    seen = sorted(p for _, p in procs())
    check("the helper runs under the app's id, from libexec", seen == [PKG + "/app.elf", PKG + "/libexec/probe"], str(seen))
    check("and is gone when it ends", gone(15))
    expect("its data folder is the app's", "helpers spawn 0 0 probe whoami", "R appdata /root/.appdata/helpers")

    # ---- what is refused ----
    text = run(f"{PKG}/libexec/probe whoami; echo RC=$?")
    check("a helper started by its path is refused", "R appdata" not in text and "RC=0" not in text, text)
    expect("a system app cannot start it either", f"helpertest spawnraw {PKG}/libexec/probe",
           f"R spawnraw {PKG}/libexec/probe -13")
    run("cp /data/apps/helpers/app.elf /root/tool")
    expect("a loose program has no helpers", "/root/tool spawnraw probe", "R spawnraw probe -1")
    expect("a whole path only for a helper of a library", "helpers spawnraw /data/apps/other/libexec/probe",
           "R spawnraw /data/apps/other/libexec/probe -13")
    expect("nor climb out", "helpers spawnraw ../../other/libexec/probe", "R spawnraw ../../other/libexec/probe -22")
    expect("nor a system program", "helpers spawnraw /system/apps/helpertest", "R spawnraw /system/apps/helpertest -13")
    helper = "/data/apps/engine/libexec/probe"
    expect("an app starts the helper of a library it depends on", f"engine-user spawn 0 0 {helper} whoami",
           "R appdata /root/.appdata/engine-user")
    expect("one that does not name the library reads the helper", f"helpers open {helper}", f"R open {helper} 0")
    expect("but cannot start it", f"helpers spawnraw {helper}", f"R spawnraw {helper} -13")
    expect("another app's helper is not found", "helpers spawnraw onlyother", "R spawnraw onlyother -2")
    expect("no working directory and no label", "helpers spawncwd /tmp spawnlabel sshd",
           "R spawncwd /tmp -22", "R spawnlabel sshd -22")
    expect("an unknown flag", "helpers spawn 64 0 probe", "R spawn probe -22")

    # ---- the grants are the app's ----
    expect("undecided: refused to a helper", "helpers spawn 0 0 probe socket open /root/Documents/doc.txt",
           "R socket - -13", "R open /root/Documents/doc.txt -13")
    expect("grant documents and the network", "sandbox allow helpers documents; sandbox allow helpers network; echo RC=$?", "RC=0")
    expect("the helper has the app's grants", "helpers spawn 0 0 probe socket open /root/Documents/doc.txt status 0",
           "R socket - 0", "R open /root/Documents/doc.txt 0", "R status 0 1")
    expect("a manifest in a helper changes nothing", "helpers spawn 0 0 bare open /root/Documents/doc.txt",
           "R open /root/Documents/doc.txt 0")
    expect("and the app keeps its grants after it", "helpers open /root/Documents/doc.txt status 0",
           "R open /root/Documents/doc.txt 0", "R status 0 1")

    # ---- each flag ----
    expect("no flags: every call of the app", "helpers spawn 0 0 probe socket setting clip whoami",
           "R socket - 0", "R setting - 0", "R clip - 0", "R appdata /root/.appdata/helpers")
    expect("no network", f"helpers spawn {NO_NET} 0 probe socket open /root/Documents/doc.txt",
           "R socket - -13", "R open /root/Documents/doc.txt 0")
    expect("no resolver and no network information either", f"helpers spawn {NO_NET} 0 probe resolve netinfo",
           "R resolve - -1", "R netinfo - -1")
    expect("an app with the network cannot hand a socket to a helper without it", f"helpers passsock {NO_NET} probe socket",
           "R passsock - 0", "R spawn probe -22")
    expect("nor to any other helper", "helpers passsock 0 probe socket", "R passsock - 0", "R spawn probe -22")
    expect("no windows, clipboard or settings", f"helpers spawn {NO_WINDOWS} 0 probe win clip setting socket",
           "R win - -1", "R clip - -1", "R setting - -1", "R socket - 0")
    expect("no spawning", f"helpers spawn {NO_SPAWN} 0 probe spawnraw probe", "R spawnraw probe -1")
    expect("no files: no data folder", f"helpers spawn {NO_FILES} 0 probe whoami socket", "R appdata -", "R socket - 0")
    expect("no permissions: the compute level", f"helpers spawn {NO_PERMS} 0 probe open {DATA} socket mmapx",
           f"R open {DATA} -1", "R socket - -1", "R mmapx - -1")
    expect("no executable anonymous memory without the jit permission", f"helpers spawn {NO_NET} 0 probe mmapx",
           "R mmapx - -13")

    # ---- without files: its own package, for reading, and nothing else ----
    expect("reads its own package", f"helpers spawn {NO_FILES} 0 probe open {DATA} stat {DATA} access {DATA} open {PKG}/app.elf",
           f"R open {DATA} 0", f"R stat {DATA} 0", f"R access {DATA} 0", f"R open {PKG}/app.elf 0")
    closed = ["/etc/passwd", "/root/Documents/doc.txt", "/proc/version", "/data/apps/other/lib/data.txt",
              PKG + "/../other/lib/data.txt", PKG + "/lib/../../../../etc/passwd", PKG, "/data/apps",
              "/root/.appdata/helpers/x", "/dev/null"]
    for path in closed:
        expect("cannot open " + path, f"helpers spawn {NO_FILES} 0 probe open {path}", f"R open {path} -13")
    expect("cannot stat outside it", f"helpers spawn {NO_FILES} 0 probe stat /etc/passwd access /etc/passwd",
           "R stat /etc/passwd -13", "R access /etc/passwd -13")
    expect("cannot write in it", f"helpers spawn {NO_FILES} 0 probe openw {DATA} trunc {DATA} create {PKG}/lib/new",
           f"R openw {DATA} -13", f"R trunc {DATA} -13", f"R create {PKG}/lib/new -13")
    # dirfd: a name below a folder it opened is resolved and checked like any path, so its own file opens
    expect("cannot list, not even its own", f"helpers spawn {NO_FILES} 0 probe list {PKG}/lib",
           f"R opendir {PKG}/lib 0", f"R list {PKG}/lib -1", f"R dirfd {PKG}/lib 0", f"R dirfdout {PKG}/lib -13",
           f"R dirfdw {PKG}/lib -13")
    expect("cannot change the tree", f"helpers spawn {NO_FILES} 0 probe mkdir /tmp/x unlink /tmp/x chdir /etc",
           "R mkdir /tmp/x -1", "R unlink /tmp/x -1", "R chdir /etc -1")
    expect("the package is unchanged", "cat " + DATA, "from the package")
    expect("uses a file it was handed", f"helpers passfd /root/Documents/doc.txt {NO_FILES} probe readfd 3 open /root/Documents/doc.txt",
           "R readfd 12 my-document", "R open /root/Documents/doc.txt -13")

    # ---- inheritance ----
    expect("a grandchild keeps the mask without asking for it",
           f"helpers spawn {NO_NET | NO_FILES} 0 probe spawn 0 0 probe socket open /etc/passwd open {DATA}",
           "R socket - -13", "R open /etc/passwd -13", f"R open {DATA} 0")
    expect("and adds its own", f"helpers spawn {NO_NET} 0 probe spawn {NO_WINDOWS} 0 probe socket setting",
           "R socket - -13", "R setting - -1")
    expect("a masked helper restricts itself further", f"helpers spawn {NO_NET} 0 probe restrict open {DATA} socket",
           "R restrict - 0", f"R open {DATA} -1", "R socket - -1")
    expect("without a limit 8 MB are there", "helpers spawn 0 0 probe spawn 0 0 probe alloc 8", "R alloc 8 0")
    text = run("helpers spawn 0 4096 probe spawn 0 0 probe alloc 8")
    check("a grandchild has no more memory than its parent", "R alloc 8 0" not in text and
          re.search(r"^R child probe [1-9]", text, re.M) is not None, text)

    # ---- the limit of an app, and helpers end with their parent ----
    expect("16 children of one process", "helpers sleepers 17", "R sleepers 16 -11")
    check("they end with the app", gone())
    expect("24 helpers of one app", "helpers sleepers 14 spawn 0 0 probe sleepers 16",
           "R sleepers 14 0", "R sleepers 9 -11")
    check("the whole tree ends with the app", gone())
    # typed without run(): what a background program prints comes after the prompt, so run() would wait its whole time
    start = len(out)
    qemu.stdin.write(b"helpers sleepers 3 sleep 2000 alive sleep 60000 &\r")
    qemu.stdin.flush()
    check("an app in the background starts three helpers", bool(wait_for(r"R sleepers 3 0", 20, start)))
    check("its sleeping helpers are still running", bool(wait_for(r"R alive 0 0", 20, start)))
    running = procs()
    check("an app with three helpers", len(running) == 4, str(running))
    main = [pid for pid, path in running if path.endswith("/app.elf")]
    if main:
        run("kill %d" % main[0])
    check("killing the app ends its helpers", bool(main) and gone())

    # ---- a helper never puts a question to the user (root has no desktop: an account signs in) ----
    run("useradd tester")
    check("signed in", "session:" not in run("session login tester -n"))
    run("su tester")
    time.sleep(1.5)
    start = time.time()
    expect("a helper with a window is refused without a prompt", f"helpers spawn 0 0 probe win request {DOCUMENTS} status {DOCUMENTS}",
           "R win - 0", f"R request {DOCUMENTS} 0", f"R status {DOCUMENTS} 2")
    check("at once", time.time() - start < 10)
    check("no prompt program was started", " permd " not in run("cat /proc/procs"))
    run(f"helpers win request {DOCUMENTS} &")
    time.sleep(3)
    check("the app's own request does put the question", " permd " in run("cat /proc/procs"))
    run("exit")

    text = out.decode(errors="replace")
    check("no crash", "EXCEPTION" not in text and "panic" not in text)
finally:
    qemu.kill()
    qemu.wait()
    with open(log, "wb") as f:
        f.write(out)
print("helpers: all checks passed" if not failed else f"helpers: {failed} FAILED (see {log})")
sys.exit(1 if failed else 0)
