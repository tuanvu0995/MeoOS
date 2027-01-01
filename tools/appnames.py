"""The ids and display names the system has already, read from the sources, so that an app folder cannot take
one (tools/genapps.py). A source that yields nothing stops the build: it has moved, and this file follows it."""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
C_DIRS = ("apps", "audio", "drivers", "fs", "gui", "kernel", "lib", "net", "proc", "shell", "soc")


def text(path):
    return (ROOT / path).read_text(encoding="utf-8")


def found(where, pattern, source, flags=0):
    items = re.findall(pattern, source, flags)
    if not items:
        sys.exit("appnames: nothing found for %s; tools/appnames.py needs an update" % where)
    return items


def block(where, start, source):
    """The body of the initialiser that begins with the pattern `start`."""
    return found(where, start + r"[^=;]*=\s*\{(.*?)\};", source, re.S)


def taken_names(programs=()):
    """(ids, names): {id or command: what has it} and {display name in lower case: what has it}."""
    ids, names = {}, {}

    def take(table, word, what):
        table.setdefault(word, what)

    for path in sorted((ROOT / "rust/c3apps/src/bin").glob("*.rs")):
        take(ids, path.stem, "a system program, " + str(path.relative_to(ROOT)))
    for path in sorted((ROOT / "user/tests").glob("*.c")):
        take(ids, path.stem, "a test program, " + str(path.relative_to(ROOT)))
    for name in programs:
        take(ids, name, "a program of user/user.mk")

    commands = []
    for folder in C_DIRS:
        for path in sorted((ROOT / folder).rglob("*.c")):
            source = path.read_text(encoding="utf-8")
            names_here = re.findall(r"^(?:APP|APP_STACK|APP_DEFINE|SERVICE)\(\s*(\w+)\s*,", source, re.M)
            for body in re.findall(r"struct cmd \w+\[\]\s*=\s*\{(.*?)\n\};", source, re.S):
                names_here += re.findall(r'^\s*\{\s*"([^"]+)"', body, re.M)
            commands += names_here
            for name in names_here:
                take(ids, name, "a command of " + str(path.relative_to(ROOT)))
    if len(commands) < 100:
        sys.exit("appnames: only %d commands found; tools/appnames.py needs an update" % len(commands))

    interp = text("shell/sh_interp.c")
    for name in found("shell builtins", r'\{\s*"([^"]+)"', block("shell builtins", r"builtins\[\]", interp)[0]):
        take(ids, name, "a shell builtin")
    for body in block("shell keywords", r"\bkw\[\]", interp):
        for name in re.findall(r'"([^"]+)"', body):
            take(ids, name, "a word of the shell")
    for name in found("services", r'\{\s*"([\w-]+)"\s*,', block("services", r"svc_builtins\[\]", text("kernel/svc_file.c"))[0]):
        take(ids, name, "a service")
    for name in found("aliases", r'\{\s*"([\w-]+)"\s*,', block("aliases", r"aliases\[\]", text("proc/exec.c"))[0]):
        take(ids, name, "an alias of a system program")
    for path in sorted((ROOT / "rust/pkg-samples").glob("*/package.conf")):
        for name in re.findall(r"^id\s*=\s*(\S+)", path.read_text(encoding="utf-8"), re.M):
            take(ids, name, "the package id of " + str(path.relative_to(ROOT)))

    pkg = text("sdk/kernel/pkg_format.c")
    for word in found("system words", r'"([^"]+)"', block("system words", r"system_words\[\]", pkg)[0]):
        take(ids, word, "a word reserved for the system")
        take(names, word.lower(), "a word reserved for the system")
    for app, label in found("system apps", r'\{\s*"([\w-]+)",\s*"([^"]+)"', block("system apps", r"system_apps\[\]", pkg)[0]):
        take(names, label.lower(), "the system app " + app)
    menu = block("Start menu", r"start_apps\[\]", text("gui/compositor.c"))[0]
    for label, app in found("Start menu", r'\{\s*"([^"]+)",\s*"([\w-]+)"', menu):
        take(names, label.lower(), "the Start menu entry of " + app)
    return ids, names
