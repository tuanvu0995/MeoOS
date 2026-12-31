#!/usr/bin/env python3
"""Tests of the checks of tools/genapps.py, on app folders made in a temporary directory: `python3 tools/genapps_test.py`."""
import subprocess
import sys
import tempfile
from pathlib import Path

GENAPPS = Path(__file__).resolve().parent / "genapps.py"
failed = 0


def run(folders, *options, extra=""):
    """folders: (folder, id, name, marker files). Returns the finished process and the generated table."""
    with tempfile.TemporaryDirectory() as tmp:
        confs = []
        for n, (folder, app, name, markers) in enumerate(folders):
            where = Path(tmp) / str(n) / folder
            where.mkdir(parents=True)
            (where / "package.conf").write_text("id = %s\nname = %s\nversion = 1.0.0\n%s" % (app, name, extra))
            for marker in markers:
                (where / marker).touch()
            confs.append(str(where / "package.conf"))
        out = Path(tmp) / "gen"
        done = subprocess.run([sys.executable, str(GENAPPS), *options, str(out), *confs], capture_output=True, text=True)
        listed = (out / "discovered.c").read_text() if (out / "discovered.c").exists() else ""
    return done, listed


def check(what, ok, detail=""):
    global failed
    failed += not ok
    print(("ok   " if ok else "FAIL ") + what + ("" if ok else "\n     " + detail.strip()))


def refused(what, folders, part, *options):
    done, _ = run(folders, *options)
    check(what, done.returncode != 0 and part in done.stderr, done.stderr or "accepted")


def app(app_id, name="Some App", markers=("system",), folder=None):
    return (folder or app_id, app_id, name, markers)


done, listed = run([app("good-app", "Good App")])
check("a new name is accepted and listed", done.returncode == 0 and "good-app" in listed, done.stderr)
for what, app_id in (("a shell command", "ls"), ("a shell builtin", "exit"), ("a shell keyword", "while"),
                     ("a service", "sshd"), ("a system program", "counter"), ("an alias", "tar"),
                     ("a test program", "chello"), ("a sample package", "hello-pkg"), ("a system word", "settings")):
    refused(what + " cannot be taken: " + app_id, [app(app_id)], "is taken")
refused("a crate app cannot be taken: music", [app("music")], "is taken", "--program", "music")
refused("a reserved prefix", [app("dev-thing")], "reserved")
refused("the name of an existing app", [app("files2", "Files")], "the name 'Files' is taken")
refused("the same name in two folders", [app("one", "Twin"), app("two", "twin")], "is taken")
refused("an id that is not the folder name", [app("other", folder="mine")], "differs from the folder name")
refused("a folder without the system declaration", [app("quiet", markers=())], "without the sandbox")
refused("a test fixture is checked too", [app("ls", markers=("system", "test-only"))], "is taken")
done, _ = run([app("no-icon")], extra="icon = icon.txt\n")
check("a missing icon file gives the letter tile and a note", done.returncode == 0 and "letter tile" in done.stderr,
      done.stderr)
done, listed = run([app("fixture", markers=("system", "test-only"))])
check("a test fixture is not listed by default", done.returncode == 0 and "fixture" not in listed, done.stderr)
done, listed = run([app("fixture", markers=("system", "test-only"))], "--tests")
check("a test fixture is listed with --tests", done.returncode == 0 and "fixture" in listed, done.stderr)
done, listed = run([app("boxed", markers=("system", "hidden"))])
check("a hidden app is in no list", done.returncode == 0 and "boxed" not in listed, done.stderr)
refused("a hidden app is checked too", [app("ls", markers=("system", "hidden"))], "is taken")
sys.exit(1 if failed else 0)
