#!/usr/bin/env python3
"""QEMU test of the Trash on a running system (docs/system/trash.md): the C3_trash system call and the Rust module.

usage: tools/trash-qemu-test.py [build directory]     (default: build-arm64)

Builds a test image of its own in <build directory>-trash-test (make SANDBOX_DEMO=1), boots it without a
display and drives the serial console; no host network port is used. The probe is the Sandbox Demo program,
which only the test image contains: `sandboxdemo` is the copy in the system image (a system app, it may read
the trash folders), `demo` is the same program installed as a sandboxed app.

Checked: a file, a folder with its content, a name with a space, a clash of names; the info file and the
owner and mode of the trash folders; what is refused; one user cannot trash another user's file; a trash
folder that belongs to somebody else is not used; a sandboxed app trashes only where it may write and sees
nothing of the trash; restore (also when the place is taken); the trash survives a reboot; empty; an item
trashed while a program has a file of it open; and trash-clean with the clock not set, a wrong clock, the setting off, and items older and younger than 30 days; a folder too deep to be
deleted inside the trash; and, on a second small disk, a full disk."""
import os
import re
import subprocess
import sys
import threading
import time

build = (sys.argv[1] if len(sys.argv) > 1 else "build-arm64").rstrip("/") + "-trash-test"
root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
made = subprocess.run(["make", "-C", root, "BUILD=" + build, "SANDBOX_DEMO=1"], capture_output=True, text=True)
if made.returncode:
    print(made.stdout[-2000:] + made.stderr[-2000:])
    sys.exit("trash: cannot build the test image")
build = os.path.join(root, build) if not os.path.isabs(build) else build
disk = os.path.join(build, "disk-trash.img")
log = os.path.join(build, "trash-test.log")
with open(disk, "wb") as f:
    f.truncate(64 << 20)
open(log, "wb").close()
failed = 0
qemu = None
out = bytearray()


def boot():
    global qemu, out
    out = bytearray()
    qemu = subprocess.Popen(
        ["qemu-system-aarch64", "-M", "virt,gic-version=2", "-cpu", "cortex-a57", "-smp", os.environ.get("QEMU_SMP", "2"), "-m", "128M",
         "-kernel", os.path.join(build, "c3os.elf"), "-global", "virtio-mmio.force-legacy=false",
         "-drive", f"file={disk},if=none,format=raw,id=hd0", "-device", "virtio-blk-device,drive=hd0",
         "-display", "none", "-serial", "stdio", "-monitor", "none",
         "-rtc", "base=2000-01-01"],    # no usable hardware clock: the test sets the time, or leaves it unset
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    proc, buf = qemu, out

    def reader():
        while True:
            data = proc.stdout.read1(4096)
            if not data:
                break
            buf.extend(data)
            with open(log, "ab") as f:
                f.write(data)

    threading.Thread(target=reader, daemon=True).start()
    ok = wait_for("login:", 40)
    time.sleep(0.5)
    run("root")
    return ok


def shutdown():
    run("sync")         # SenFS keeps changes in memory for some seconds (docs/system/filesystem.md, "Durability")
    time.sleep(0.5)     # for the console to drain
    qemu.kill()
    qemu.wait()


def wait_for(text, seconds):
    end = time.time() + seconds
    while time.time() < end:
        if text.encode() in out:
            return True
        time.sleep(0.05)
    return False


def run(cmd, seconds=20):
    """Type a command and return what it printed up to the next prompt."""
    start = len(out)
    qemu.stdin.write((cmd + "\r").encode())
    qemu.stdin.flush()
    end = time.time() + seconds
    while time.time() < end:
        text = out[start:].decode(errors="replace")
        if "@meoos" in text and text.rstrip().endswith(("#", "$")):
            return text.replace("\r", "")
        time.sleep(0.05)
    return out[start:].decode(errors="replace").replace("\r", "")


def status(cmd):
    """Exit status of a command, and its output."""
    text = run(cmd + "; echo RC=$?")
    m = re.search(r"^RC=(\d+)", text, re.M)
    return (int(m.group(1)) if m else -1), text


def check(name, ok, detail=""):
    global failed
    print(("ok   " if ok else "FAIL ") + name + (("\n     " + detail.strip().replace("\n", "\n     ")) if not ok and detail else ""))
    failed += 0 if ok else 1


def expect(name, cmd, want):
    rc, text = status(cmd)
    check(name, rc == want, text)


def refused(name, cmd, word="Denied"):
    """The command fails and names this TrashError."""
    rc, text = status(cmd)
    check(name, rc == 1 and word in text, text)


try:
    check("boot", boot(), out.decode(errors="replace")[-400:])
    T = "/root/.trash"

    # a file
    run("echo hello > /root/a.txt")
    expect("trash a file", "sandboxdemo trash /root/a.txt", 0)
    expect("the file left its place", "cat /root/a.txt", 1)
    check("the file is in the trash", "hello" in run(f"cat {T}/files/a.txt"))
    text = run(f"cat {T}/info/a.txt.trashinfo")
    check("info file: header, path and date",
          "[Trash Info]" in text and "Path=/root/a.txt" in text and
          re.search(r"DeletionDate=\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d", text) is not None, text)
    for d in (T, T + "/files", T + "/info"):
        text = run("stat " + d)
        check(f"{d}: a folder of the user, mode 0700", "directory" in text and "(0700/" in text and "Uid: (0/" in text, text)

    # a folder with its content, a name that needs escaping, a clash of names
    run("mkdir /root/proj /root/proj/sub; echo deep > /root/proj/sub/f.txt")
    expect("trash a folder", "sandboxdemo trash /root/proj", 0)
    check("its content went with it", "deep" in run(f"cat {T}/files/proj/sub/f.txt"))
    expect("a relative path is resolved against the working directory", "cd /root; echo r > rel.txt; sandboxdemo trash rel.txt", 0)
    run('sandboxdemo write "/root/my file.txt"')
    expect("trash a name with a space", 'sandboxdemo trash "/root/my file.txt"', 0)
    check("the path is percent-encoded", "Path=/root/my%20file.txt" in run(f'cat "{T}/info/my file.txt.trashinfo"'))
    run("echo second > /root/a.txt")
    expect("trash the same name again", "sandboxdemo trash /root/a.txt", 0)
    check("the second one got a number", "second" in run(f"cat {T}/files/a.txt.2"))
    check("the first one was not replaced", "hello" in run(f"cat {T}/files/a.txt"))
    check("both name the same origin", "Path=/root/a.txt" in run(f"cat {T}/info/a.txt.2.trashinfo"))
    text = run("sandboxdemo trash-list")
    check("the system app lists the trash",
          all(re.search(p, text, re.M) for p in (r"^a\.txt from=/root/a\.txt dir=false dated=true", r"^a\.txt\.2 from=/root/a\.txt",
                                                 r"^proj from=/root/proj dir=true", r"^my file\.txt from=/root/my file\.txt")), text)
    check("the total counts what is inside folders", re.search(r"^(\d+) bytes", text, re.M) is not None and
          int(re.search(r"^(\d+) bytes", text, re.M).group(1)) == 6 + 5 + 2 + 5 + 7, text)

    # refusals
    refused("a missing file", "sandboxdemo trash /root/nothing", "NotFound")
    refused("the root directory", "sandboxdemo trash /")
    refused("the home directory", "sandboxdemo trash /root")
    refused("the trash folder", f"sandboxdemo trash {T}")
    refused("an item in the trash", f"sandboxdemo trash {T}/files/a.txt")
    refused("an info file", f"sandboxdemo trash {T}/info/a.txt.trashinfo")
    refused("a virtual file", "sandboxdemo trash /proc/version")
    refused("a mount point", "sandboxdemo trash /proc")
    check("refusals changed nothing", "hello" in run(f"cat {T}/files/a.txt") and "version" in run("ls /proc"))

    # users: the rule for deleting applies
    run("useradd ann; useradd bob")
    run("echo hers > /home/ann/h.txt; chown ann /home/ann/h.txt; echo roots > /home/ann/r.txt")
    run("echo shared > /tmp/root.txt; echo keepme > /root/other.txt")
    run("mkdir /home/ann/locked; echo in > /home/ann/locked/in.txt; chown ann /home/ann/locked")
    run("mkdir /home/ann/rootdir")
    run("su ann")
    refused("another user's file in a folder she cannot write", "sandboxdemo trash /root/other.txt")
    refused("another user's file in a sticky folder", "sandboxdemo trash /tmp/root.txt")
    refused("a folder she can remove from her home but not write into", "sandboxdemo trash /home/ann/rootdir")
    expect("her own file", "sandboxdemo trash /home/ann/h.txt", 0)
    expect("a file of someone else in her own folder (she may delete it)", "sandboxdemo trash /home/ann/r.txt", 0)
    expect("her own folder with content", "sandboxdemo trash /home/ann/locked", 0)
    text = run("sandboxdemo trash-list")
    check("she sees her own trash only", "h.txt from=/home/ann/h.txt" in text and "a.txt" not in text.replace("h.txt", ""), text)
    run("exit")
    check("the other files are where they were", "keepme" in run("cat /root/other.txt") and "shared" in run("cat /tmp/root.txt"))
    text = run("stat /home/ann/.trash")
    check("her trash belongs to her", "(0700/" in text and "/ann)" in text, text)
    check("root's trash did not get her file", "No such file" in run(f"cat {T}/files/h.txt"))

    # a trash folder that is not the user's own is not used
    run("mkdir /home/bob/.trash; echo bobsfile > /home/bob/b.txt; chown bob /home/bob/b.txt")
    run("su bob")
    refused("a trash folder owned by someone else", "sandboxdemo trash /home/bob/b.txt", "NoTrashOnVolume")
    run("exit")
    check("the file stays", "bobsfile" in run("cat /home/bob/b.txt"))
    check("nothing was put there", "files" not in run("ls /home/bob/.trash"))
    run("rmdir /home/bob/.trash; echo not-a-folder > /home/bob/.trash; chown bob /home/bob/.trash")
    run("su bob")
    refused("a file in the place of the trash folder", "sandboxdemo trash /home/bob/b.txt", "NoTrashOnVolume")
    run("exit")

    # a sandboxed app
    run("mkdir /root/Documents; echo doc > /root/Documents/d.txt; echo doc2 > /root/Documents/d2.txt")
    expect("install a sandboxed copy of the demo", "sandbox install sandboxdemo demo Sandbox Demo", 0)
    refused("sandboxed, without the folder permission", "demo trash /root/Documents/d.txt")
    check("the file stays", "doc" in run("cat /root/Documents/d.txt"))
    expect("grant Documents", "sandbox allow demo documents", 0)
    expect("sandboxed, with the folder permission", "demo trash /root/Documents/d.txt", 0)
    check("it is in the user's trash", "doc" in run(f"cat {T}/files/d.txt"))
    refused("the permission does not reach outside the folder", "demo trash /root/other.txt")
    refused("an item in the trash, from a sandboxed app", f"demo trash {T}/files/a.txt")
    text = run("demo trash-list")
    check("a sandboxed app sees an empty trash", re.search(r"^0 bytes", text, re.M) is not None and "from=" not in text, text)
    expect("it cannot read what it trashed", f"demo read {T}/files/d.txt", 1)
    rc, text = status("demo trash-restore d.txt")
    check("it cannot bring anything back", rc == 1 and "doc" in run(f"cat {T}/files/d.txt"), text)
    rc, text = status("demo trash-empty")
    check("it cannot empty the trash", "0 deleted" in text and "doc" in run(f"cat {T}/files/d.txt"), text)

    # restore
    text = run("sandboxdemo trash-restore a.txt.2")
    check("restore to the place it came from", "restored to /root/a.txt" in text and "second" in run("cat /root/a.txt"), text)
    text = run("sandboxdemo trash-restore a.txt")
    check("the place is taken: a free name next to it", "restored to /root/a 2.txt" in text and "hello" in run('cat "/root/a 2.txt"'), text)
    check("what took the place was not replaced", "second" in run("cat /root/a.txt"))
    text = run("sandboxdemo trash-restore proj")
    check("restore a folder", "restored to /root/proj" in text and "deep" in run("cat /root/proj/sub/f.txt"), text)
    expect("restoring twice fails", "sandboxdemo trash-restore proj", 1)
    check("restored items left no info file", "No such file" in run(f"cat {T}/info/proj.trashinfo"))

    # the trash survives a reboot
    shutdown()
    check("reboot", boot())
    text = run("sandboxdemo trash-list")
    check("the trash is still there", "my file.txt from=/root/my file.txt" in text and "d.txt from=/root/Documents/d.txt" in text and
          "rel.txt from=/root/rel.txt" in text, text)
    text = run('sandboxdemo trash-restore "my file.txt"')
    check("restore after a reboot", "restored to /root/my file.txt" in text and "demo" in run('cat "/root/my file.txt"'), text)

    # empty
    text = run("sandboxdemo trash-empty")
    check("empty deletes what is left", "2 deleted" in text, text)
    text = run("sandboxdemo trash-list")
    check("nothing is listed", re.search(r"^0 bytes", text, re.M) is not None and "from=" not in text, text)
    check("no item and no info file is left", run(f"ls {T}/files").count("\n") <= 2 and "trashinfo" not in run(f"ls {T}/info"))
    check("ann's trash was not touched", "hers" in run("cat /home/ann/.trash/files/h.txt"))
    expect("the trash works again after emptying", "sandboxdemo trash /root/a.txt", 0)

    # hardening: trash folder names are refused anywhere, and an open trash folder is closed again
    refused("root takes nothing out of another user's trash", "sandboxdemo trash /home/ann/.trash/files/h.txt")
    check("her item and its info file are still there", "hers" in run("cat /home/ann/.trash/files/h.txt") and
          "Path=/home/ann/h.txt" in run("cat /home/ann/.trash/info/h.txt.trashinfo"))
    run("mkdir /root/work /root/work/.trash; echo mine > /root/work/.trash/note.txt")
    refused("a folder of one's own that is named .trash", "sandboxdemo trash /root/work/.trash")
    refused("a file in such a folder", "sandboxdemo trash /root/work/.trash/note.txt")
    run(f"chmod 755 {T} {T}/files {T}/info; echo again > /root/again.txt")
    expect("trash with the folders opened by hand", "sandboxdemo trash /root/again.txt", 0)
    for d in (T, T + "/files", T + "/info"):
        text = run("stat " + d)
        check(f"{d}: mode 0700 again", "(0700/" in text, text)

    # an item that is trashed while a program has a file of it open and goes on writing
    def late_writes(text):
        return " ".join(w for w in ("one", "two") if w in text) or "none"

    run("mkdir /root/od; echo before > /root/od/open.txt")
    run("sandboxdemo hold /root/od/open.txt &")
    time.sleep(1)
    expect("trash a folder while a file in it is open for writing", "sandboxdemo trash /root/od", 0)
    time.sleep(5)
    check("the system still answers after the writer closed", "alive" in run("echo al''ive"))
    text = run(f"cat {T}/files/od/open.txt")
    check("the file in the trashed folder has everything, also what was written afterwards",
          all(w in text for w in ("before", "one", "two")), text)
    text = run("sandboxdemo trash-restore od")
    check("the folder comes back with the file", "restored to /root/od" in text and
          all(w in run("cat /root/od/open.txt") for w in ("before", "one", "two")), text)

    run("echo before > /root/open.txt")
    run("sandboxdemo hold /root/open.txt &")
    time.sleep(1)
    expect("trash a file while it is open for writing", "sandboxdemo trash /root/open.txt", 0)
    time.sleep(5)
    check("the system still answers after the writer closed", "alive" in run("echo al''ive"))
    text = run(f"cat {T}/files/open.txt")
    check("what was in the file before it was opened is intact in the trash", "before" in text, text)
    print("note the open file in the trash has of the late writes: " + late_writes(text))
    check("the writer did not create a new file at the old place", "No such file" in run("cat /root/open.txt"))
    text = run("sandboxdemo trash-restore open.txt")
    check("the file comes back", "restored to /root/open.txt" in text and "before" in run("cat /root/open.txt"), text)
    check("nothing crashed", "EXCEPTION" not in out.decode(errors="replace") and "panic" not in out.decode(errors="replace"))

    # automatic cleaning (trash-clean). Old items are faked by writing info files, which root's shell may do.
    def fake(name, date):
        run(f"echo x > {T}/files/{name}")
        if date:
            info = f"{T}/info/{name}.trashinfo"
            run(f'echo "[Trash Info]" > {info}; echo "Path=/root/{name}" >> {info}; echo "DeletionDate={date}" >> {info}')

    def in_trash(name):
        return "No such file" not in run(f"cat {T}/files/{name}")

    fake("old.txt", "2027-01-01T00:00:00")
    fake("new.txt", "2027-02-20T00:00:00")
    fake("future.txt", "2027-06-01T00:00:00")
    fake("nodate.txt", None)
    expect("trash-clean with the clock not set: nothing to do", "trash-clean", 0)
    check("nothing was removed while the clock is not set", in_trash("old.txt"))
    run('date -s "2020-01-01 00:00:00"')
    expect("trash-clean with a clock before the build date: nothing to do", "trash-clean", 0)
    check("nothing was removed with a wrong clock", in_trash("old.txt"))
    run('date -s "2027-03-01 12:00:00"')
    expect("switch automatic cleaning off", "settings set trash.autoclean 0", 0)
    expect("trash-clean with the setting off: nothing to do", "trash-clean", 0)
    check("nothing was removed with the setting off", in_trash("old.txt"))
    expect("switch automatic cleaning on", "settings set trash.autoclean 1", 0)
    rc, text = status("trash-clean")
    check("trash-clean removes what is older than 30 days", rc == 0 and "1 item removed" in text and not in_trash("old.txt"), text)
    check("its info file went with it", "No such file" in run(f"cat {T}/info/old.txt.trashinfo"))
    check("younger items, a date in the future and an item without a date stay",
          in_trash("new.txt") and in_trash("future.txt") and in_trash("nodate.txt") and in_trash("a.txt"))
    rc, text = status("trash-clean")
    check("running it again does nothing", rc == 0 and "removed" not in text, text)
    run("su ann")
    expect("another user runs it on her own trash", "trash-clean", 0)
    run("exit")
    check("her items, trashed while the clock was not set, stay", "hers" in run("cat /home/ann/.trash/files/h.txt"))

    # a folder so deep that its content cannot be reached once it is in the trash (paths end at 127 bytes)
    deep, inner = "/root/deep", "/root/deep"
    run("mkdir " + deep)
    for i in range(3):
        inner += "/" + chr(ord("a") + i) * 30
        run("mkdir " + inner)
    inner += "/" + "f" * 20
    run(f"echo far > {inner}; echo near > /root/plain.txt")
    check("the deep file exists at a path of 124 bytes", len(inner) == 124 and "far" in run("cat " + inner))
    expect("trash the deep folder", "sandboxdemo trash " + deep, 0)
    expect("trash another item", "sandboxdemo trash /root/plain.txt", 0)
    rc, text = status("sandboxdemo trash-empty")
    check("empty reports that a path is too long", rc == 1 and "PathTooLong" in text, text)
    text = run("sandboxdemo trash-list")
    check("empty went on with the rest: only the deep folder is left",
          "deep from=/root/deep" in text and "from=/root/plain.txt" not in text and "from=/root/again.txt" not in text, text)
    text = run("sandboxdemo trash-restore deep")
    check("the deep folder can be restored", "restored to /root/deep" in text and "far" in run("cat " + inner), text)
    expect("and deleted in place", "rm -r /root/deep", 0)
    check("the trash is empty afterwards", "from=" not in run("sandboxdemo trash-list"))

    check("no crash on the first disk", "EXCEPTION" not in out.decode(errors="replace") and "panic" not in out.decode(errors="replace"))

    # a full disk: a second, small disk that is filled to the last block
    shutdown()
    disk = os.path.join(build, "disk-trash-small.img")
    with open(disk, "wb") as f:
        f.truncate(4 << 20)
    check("boot with a small, empty disk", boot(), out.decode(errors="replace")[-400:])
    run("useradd dan; echo dans > /home/dan/f.txt; chown dan /home/dan/f.txt; echo roots > /root/full.txt")
    # eve has trash folders already, and small files to put into them once nothing is left. Their names are long
    # so that 40 info files cannot fit into the one block the info folder has.
    many = 40

    def small(i):
        return f"s{i}-" + "n" * 40

    run("useradd eve; su eve")
    run("echo first > /home/eve/first.txt; sandboxdemo trash /home/eve/first.txt")
    for i in range(many):
        run(f"echo eve-{i} > /home/eve/{small(i)}")
    run("exit")
    text = run("sandboxdemo fill /tmp", 300)
    # nothing more can be written, neither a large file nor five bytes. (df is no measure of this: SenFS keeps
    # a reserve for deleting that df counts as available.)
    check("the disk is full", "disk full after" in text and "No space" in run("cp /tmp/fill-0 /root/more.txt")
          and "No space" in run("echo more > /root/small.txt"), text + run("df"))
    run("su dan")
    refused("trash on a full disk, as a user without a trash folder yet", "sandboxdemo trash /home/dan/f.txt", "NoSpace")
    run("exit")
    check("the item is where it was", "dans" in run("cat /home/dan/f.txt"))
    check("no info file was left", "trashinfo" not in run("ls /home/dan/.trash/info"))
    refused("the same for root", "sandboxdemo trash /root/full.txt", "NoSpace")
    check("root's item is where it was", "roots" in run("cat /root/full.txt"))
    # With the folders there, a small info file and a rename may still fit into the directories' own blocks.
    # Go on until one does not: that item must stay, and leave nothing behind.
    run("su eve")
    moved = 0
    for i in range(many):
        rc, text = status(f"sandboxdemo trash /home/eve/{small(i)}")
        if rc:
            break
        moved += 1
    check("trashing on a full disk ends with NoSpace", rc == 1 and "NoSpace" in text, f"moved {moved}: {text}")
    run("exit")
    print(f"note items that still fitted into eve's trash on the full disk: {moved}")
    check("the refused item is where it was", f"eve-{moved}" in run(f"cat /home/eve/{small(moved)}"))
    infos = run("ls /home/eve/.trash/info")
    check("no info file and no item of it is in the trash", f"{small(moved)}.trashinfo" not in infos
          and "No such file" in run(f"cat /home/eve/.trash/files/{small(moved)}"), infos)
    check("what was moved before is complete", all(
        f"{small(i)}.trashinfo" in infos and f"eve-{i}" in run(f"cat /home/eve/.trash/files/{small(i)}") for i in range(moved)), infos)
    run("rm /tmp/fill-0 /tmp/fill-1")
    expect("with space again the same call works", "sandboxdemo trash /root/full.txt", 0)
    check("and the item is in the trash", "roots" in run("cat /root/.trash/files/full.txt"))
    text = out.decode(errors="replace")
    check("no crash", "EXCEPTION" not in text and "panic" not in text)
finally:
    if qemu:
        qemu.kill()
print("trash: all checks passed" if not failed else f"trash: {failed} FAILED (see {log})")
sys.exit(1 if failed else 0)
