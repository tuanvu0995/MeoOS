#!/usr/bin/env python3
"""Make the pinned list of the developer tools (docs/packages/developer-tools.md): which Debian packages `devtools install`
downloads to get gcc and make, and which links it makes.

    python3 tools/devtools-list.py --snapshot 20261225T000000Z --keyring <keys.gpg> [--cache <dir>] \\
        -o devtools/toolchain-amd64.list

On a developer's computer; needs Python 3 and gpg. The index is checked as for the codec add-on
(tools/codecs-list.py, whose code this uses). The list names whole packages with size and SHA-256. A Debian package
also holds symbolic links, which MeoOS cannot make: the list names each as a hard link to the file it leads to.
Every library that an installed program needs is checked to be among the installed files."""
import argparse, importlib.util, os, posixpath, shutil, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("codecs_list", os.path.join(HERE, "codecs-list.py"))
deb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(deb)

ROOT_PACKAGES = ("gcc", "libc6-dev", "make", "dash", "bash", "coreutils", "grep", "sed", "python3", "git")
# Dependencies of those that are left out: the sanitizer libraries (their shadow memory is not supported), the extra
# character sets of iconv, what only a packaged Debian system uses, git's Perl commands (Perl cannot load its modules
# in a marked program) and git's manual pages.
LEFT_OUT = ("libasan8", "libtsan2", "libhwasan0", "liblsan0", "libubsan1", "libc-gconv-modules-extra",
            "openssl-provider-legacy", "perl", "liberror-perl", "git-man")
# What is not unpacked. `kept()` in rust/software/src/devtools.rs is the same rule.
SKIPPED = ("usr/share/doc", "usr/share/man", "usr/share/info", "usr/share/locale", "usr/share/lintian",
           "usr/share/bash-completion", "etc", "var")
# Debian gives git one name for each built-in command, all links to one file. git runs a built-in by itself, and one
# folder of senfs cannot hold that many names of one file (docs/packages/developer-tools.md): these are not made.
GIT_BUILTIN = ("usr/lib/git-core/git-", "usr/lib/git-core/git")
# Names that Debian makes when a package is configured, not in its files: (name, what it leads to)
MADE = (("usr/bin/cc", "usr/bin/gcc"), ("usr/bin/sh", "usr/bin/dash"))


def kept(path):
    return not any(path == s or path.startswith(s + "/") for s in SKIPPED)


def closure(packages):
    seen, todo = set(), list(ROOT_PACKAGES)
    while todo:
        n = todo.pop()
        if n in seen or n in LEFT_OUT:
            continue
        seen.add(n)
        for dep in (packages[n].get("Pre-Depends", "") + "," + packages[n].get("Depends", "")).split(","):
            for alt in (a.split()[0].split(":")[0] for a in dep.split("|") if a.strip()):
                if alt in packages:
                    todo.append(alt)
                    break
    return sorted(seen)


def main():
    ap = argparse.ArgumentParser(add_help=False)
    for name in ("--snapshot", "--keyring", "-o"):
        ap.add_argument(name, required=True)
    ap.add_argument("--cache")
    args = ap.parse_args()
    machine, triplet, loader = deb.ARCHES["amd64"]
    cache = args.cache or tempfile.mkdtemp(prefix="devtools-list-")
    os.makedirs(cache, exist_ok=True)
    base = "https://snapshot.debian.org/archive/debian/" + args.snapshot
    try:
        packages = deb.index(base, "amd64", cache, args.keyring)
        chosen = closure(packages)
        files, links = {}, {}
        for n in chosen:
            d = packages[n]
            path = deb.fetch("%s/%s" % (base, d["Filename"].replace("+", "%2b")),
                             os.path.join(cache, d["SHA256"] + ".deb"), d["SHA256"])
            f, l = deb.deb_files(path)
            files.update({p: b for p, b in f.items() if kept(p)})
            links.update({p: t for p, t in l.items() if kept(p)})
        links.update(dict(MADE))
        # The programs ask for the loader under /lib64, which on Debian is a link to /usr/lib64.
        links["lib64/" + loader] = "usr/lib64/" + loader

        def resolve(path):
            for _ in range(8):
                if path in files:
                    return path
                path = links.get(path, "")
            return None

        hard = []
        for name in sorted(links):
            target = resolve(name)
            if name.startswith(GIT_BUILTIN[0]) and target == GIT_BUILTIN[1]:
                continue
            if target:
                hard.append((name, target))
            else:
                print("devtools-list: left out, leads nowhere: %s -> %s" % (name, links[name]), file=sys.stderr)

        present = {posixpath.basename(p) for p in list(files) + [n for n, _ in hard]}
        for path, body in sorted(files.items()):
            if body[:4] == b"\x7fELF" and body[16] in (2, 3):
                missing = [n for n in deb.needed(body, path) if n not in present]
                if missing:
                    deb.die("%s needs %s, which no chosen package holds" % (path, ", ".join(missing)))

        installed = sum(len(b) for b in files.values())
        out = ["meoos-devtools 1",
               "version gcc%s+%s" % (packages["gcc"]["Version"].split(":")[-1].split("-")[0], args.snapshot[:8]),
               "arch " + machine, "snapshot " + args.snapshot, "installed %d" % installed]
        for n in chosen:
            d = packages[n]
            out.append("package %s %s %s %s %s" % (n, d["Version"], d["Size"], d["SHA256"], d["Filename"]))
        out += ["link %s %s" % pair for pair in hard]
        with open(args.o, "w", encoding="utf-8") as f:
            f.write("\n".join(out) + "\n")
        print("%s: %d packages, %.1f MiB to download, %.1f MiB installed, %d files, %d links" % (
            args.o, len(chosen), sum(int(packages[n]["Size"]) for n in chosen) / 2**20, installed / 2**20,
            len(files), len(hard)))
    finally:
        if not args.cache:
            shutil.rmtree(cache, ignore_errors=True)


if __name__ == "__main__":
    main()
