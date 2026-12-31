#!/usr/bin/env python3
"""Checks rust/archive against other programs: Python's zipfile and tarfile, and tar, gzip, zip, unzip if installed.

Usage: python3 tools/archive-test.py [--large]     (--large adds a file of 4.3 GB; needs 14 GB of disk and some minutes)
Builds the example program rust/archive/examples/arc.rs with cargo and works in a temporary directory.
"""
import gzip, io, os, random, shutil, subprocess, sys, tarfile, tempfile, zipfile
import hostsdk  # noqa: F401  (SDKROOT on macOS)

CRATE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "rust", "archive")
failures = 0


def check(name, ok, detail=""):
    global failures
    failures += not ok
    print(("ok    " if ok else "FAIL  ") + name + ("" if ok else f"  {detail}"), flush=True)


def run(*args, cwd=None):
    p = subprocess.run(args, cwd=cwd, capture_output=True, text=True)
    return p.returncode, p.stdout.strip(), p.stderr.strip()


def sample(root):
    rnd = random.Random(1)
    files = {
        "empty": b"", "text.txt": b"The same line again.\n" * 5000, "noise.bin": rnd.randbytes(300_000),
        "a folder/sub/run.sh": b"#!/bin/sh\n", "ti\u1ebfng Vi\u1ec7t.txt": b"x", "a folder/" + "n" * 150: b"long name",
        "/".join(["deep"] * 60) + "/file": b"long path", "/".join(["deep"] * 35) + "/file": b"fits ustar",
    }
    for name, data in files.items():
        path = os.path.join(root, name)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as f:
            f.write(data)
        os.utime(path, (1_700_000_000, 1_700_000_000))
    os.makedirs(os.path.join(root, "empty folder"))
    os.chmod(os.path.join(root, "a folder/sub/run.sh"), 0o755)


def tree(root):
    found = {}
    for folder, dirs, files in os.walk(root):
        for d in dirs:
            found[os.path.relpath(os.path.join(folder, d), root)] = None
        for f in files:
            path = os.path.join(folder, f)
            with open(path, "rb") as h:
                found[os.path.relpath(path, root)] = (h.read(), os.access(path, os.X_OK))
    return found


def fresh(tmp):
    return tempfile.mkdtemp(dir=tmp)


def python_writes(tmp):
    """Archives made by Python: every tar dialect, stored and deflated zip."""
    made = []
    for fmt, label in [(tarfile.USTAR_FORMAT, "ustar"), (tarfile.GNU_FORMAT, "gnu"), (tarfile.PAX_FORMAT, "pax")]:
        for mode, ext in [("w", "tar"), ("w:gz", "tar.gz")]:
            path = os.path.join(tmp, f"py-{label}.{ext}")
            try:
                with tarfile.open(path, mode, format=fmt) as t:
                    t.add(os.path.join(tmp, "src"), "src")
                made.append(path)
            except ValueError:  # ustar cannot hold the long names
                os.unlink(path)
    for method, label in [(zipfile.ZIP_STORED, "stored"), (zipfile.ZIP_DEFLATED, "deflated")]:
        path = os.path.join(tmp, f"py-{label}.zip")
        with zipfile.ZipFile(path, "w", method) as z:
            for folder, dirs, files in os.walk(os.path.join(tmp, "src")):
                for n in sorted(dirs + files):
                    full = os.path.join(folder, n)
                    z.write(full, os.path.relpath(full, tmp))
        made.append(path)
    # sizes unknown when the header is written: data descriptors and zip64 local headers
    path = os.path.join(tmp, "py-stream.zip")
    with open(path, "wb") as raw, zipfile.ZipFile(Unseekable(raw), "w", zipfile.ZIP_DEFLATED) as z:
        for name, value in tree(os.path.join(tmp, "src")).items():
            info = zipfile.ZipInfo("src/" + name + ("/" if value is None else ""))
            info.external_attr = (0o755 if value and value[1] else 0o644) << 16
            info.compress_type = zipfile.ZIP_DEFLATED
            with z.open(info, "w", force_zip64=True) as f:
                f.write(value[0] if value else b"")
    made.append(path)
    return made


class Unseekable(io.RawIOBase):
    def __init__(self, raw):
        self.raw = raw

    def writable(self):
        return True

    def write(self, data):
        return self.raw.write(data)


def tools_write(tmp):
    """Archives made by the installed command-line tools."""
    made = []
    # macOS tar otherwise adds an AppleDouble "._name" entry for every file with extended attributes.
    os.environ["COPYFILE_DISABLE"] = "1"
    for tool, name, args in [
        ("tar", "tool.tar", ["tar", "cf"]), ("tar", "tool.tgz", ["tar", "czf"]), ("zip", "tool.zip", ["zip", "-qr"]),
        ("zip", "tool-dot.zip", ["zip", "-qr"]),
    ]:
        if not shutil.which(tool):
            print(f"skip  {name}: {tool} is not installed")
            continue
        path = os.path.join(tmp, name)
        code, _, err = run(*args, path, "./src" if "dot" in name else "src", cwd=tmp)
        check(f"make {name}", code == 0, err)
        made.append(path)
    return made


def reads(arc, tmp, want):
    for path in python_writes(tmp) + tools_write(tmp):
        for merge in [[], ["merge"]]:
            dest = fresh(tmp)
            code, _, err = run(arc, "extract", path, dest, *merge)
            ok = code == 0 and not err and os.listdir(dest) == ["src"] and tree(os.path.join(dest, "src")) == want
            check(f"extract {os.path.basename(path)} {' '.join(merge)}", ok, err)
    plain = os.path.join(tmp, "text.txt.gz")
    with gzip.open(plain, "wb") as f:
        f.write(want["text.txt"][0])
    dest = fresh(tmp)
    code, out, err = run(arc, "extract", plain, dest)
    check("extract a plain .gz", code == 0 and tree(dest) == {"text.txt": want["text.txt"]}, err)


def writes(arc, tmp, want):
    for fmt, name in [("zip", "ours.zip"), ("tar", "ours.tar"), ("tgz", "ours.tar.gz")]:
        code, path, err = run(arc, "compress", tmp, fmt, name, "src")
        check(f"compress {name}", code == 0, err)
        if fmt == "zip":
            with zipfile.ZipFile(path) as z:
                check(f"Python tests {name}", z.testzip() is None)
                times = {i.date_time for i in z.infolist() if i.filename.endswith("text.txt")}
                check(f"time in {name}", times == {(2023, 11, 14, 22, 13, 20)}, times)
                dest = fresh(tmp)
                z.extractall(dest)
                got = {k: v and v[0] for k, v in tree(os.path.join(dest, "src")).items()}
                check(f"Python extracts {name}", got == {k: v and v[0] for k, v in want.items()})
        else:
            with tarfile.open(path) as t:
                dest = fresh(tmp)
                t.extractall(dest, **({"filter": "data"} if hasattr(tarfile, "data_filter") else {}))
                check(f"Python extracts {name}", tree(os.path.join(dest, "src")) == want)
                member = t.getmember("src/text.txt")
                check(f"time in {name}", member.mtime == 1_700_000_000, member.mtime)
        tool = ["unzip", "-q", path, "-d"] if fmt == "zip" else ["tar", "xf", path, "-C"]
        if shutil.which(tool[0]):
            dest = fresh(tmp)
            code, _, err = run(*tool, dest)
            ok = code == 0 and not err and tree(os.path.join(dest, "src")) == want
            check(f"{tool[0]} extracts {name}", ok, err)


def large(arc, tmp):
    """A file that stays over 4 GB when compressed, and a small one after it, through every format and back."""
    os.mkdir(os.path.join(tmp, "big"))
    piece = random.Random(2).randbytes(1 << 20)
    with open(os.path.join(tmp, "big", "file"), "wb") as f:
        for _ in range(4400):
            f.write(piece)  # repeats only at a distance that deflate cannot see
    with open(os.path.join(tmp, "big", "later"), "wb") as f:
        f.write(b"position over 4 GB")
    for fmt in ["zip", "tar", "tgz"]:
        code, path, err = run(arc, "compress", tmp, fmt, f"big.{fmt}", "big")
        check(f"compress 4.3 GB to {fmt}", code == 0, err)
        dest = fresh(tmp)
        code, _, err = run(arc, "extract", path, dest)
        same = code == 0 and run("diff", "-r", os.path.join(tmp, "big"), os.path.join(dest, "big"))[0] == 0
        check(f"extract 4.3 GB from {fmt}", same, err)
        if fmt == "zip":
            with zipfile.ZipFile(path) as z:
                check("Python tests the 4.3 GB zip", z.testzip() is None)
        shutil.rmtree(dest)
        os.unlink(path)


def main():
    subprocess.run(["cargo", "build", "--release", "--example", "arc"], cwd=CRATE, check=True)
    target = os.environ.get("CARGO_TARGET_DIR", os.path.join(CRATE, "target"))
    arc = os.path.join(target, "release", "examples", "arc")
    with tempfile.TemporaryDirectory() as tmp:
        sample(os.path.join(tmp, "src"))
        want = tree(os.path.join(tmp, "src"))
        reads(arc, tmp, want)
        writes(arc, tmp, want)
        if "--large" in sys.argv[1:]:
            large(arc, tmp)
    print(f"{failures} failed")
    sys.exit(failures != 0)


if __name__ == "__main__":
    main()
