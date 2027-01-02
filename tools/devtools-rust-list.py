#!/usr/bin/env python3
"""Make the pinned list of the Rust toolchain of the developer tools (docs/packages/developer-tools.md): which archives of a
Rust release `devtools install rust` downloads.

    python3 tools/devtools-rust-list.py --version 1.100.1 --keyring <keys.gpg> [--cache <dir>] \\
        -o devtools/rust-amd64.list

On a developer's computer; needs Python 3.11 and gpgv. <keys.gpg> holds the Rust project's signing key
(https://static.rust-lang.org/rust-key.gpg.ascii, then `gpg --dearmor`). The release's manifest must be signed by
it, and every archive must be the one the manifest names."""
import argparse, hashlib, os, shutil, subprocess, sys, tarfile, tempfile, tomllib, urllib.request

DIST = "https://static.rust-lang.org/dist/"
HOST = "x86_64-unknown-linux-gnu"
# The compiler, cargo, the library of the computer itself and of what MeoOS is built for: the kernel and the
# programs of the toolkit (x86_64-unknown-none), and the programs with floating point (musl).
ARCHIVES = (("rustc", HOST), ("cargo", HOST), ("rust-std", HOST), ("rust-std", "x86_64-unknown-none"),
            ("rust-std", "x86_64-unknown-linux-musl"))


def placed(name):
    """The path below /usr of an archive's member, or None. `place_rust()` in rust/software/src/devtools_rules.rs
    is the same rule."""
    parts = name.removeprefix("./").split("/", 2)
    if len(parts) < 3 or not parts[2].startswith(("bin/", "lib/", "libexec/")):
        return None
    return parts[2]


def fetch(url, path):
    if not os.path.exists(path):
        with urllib.request.urlopen(url) as got, open(path + ".part", "wb") as out:
            shutil.copyfileobj(got, out)
        os.rename(path + ".part", path)
    return path


def main():
    ap = argparse.ArgumentParser(add_help=False)
    for name in ("--version", "--keyring", "-o"):
        ap.add_argument(name, required=True)
    ap.add_argument("--cache")
    args = ap.parse_args()
    cache = args.cache or tempfile.mkdtemp(prefix="devtools-rust-list-")
    os.makedirs(cache, exist_ok=True)
    try:
        name = "channel-rust-%s.toml" % args.version
        manifest = fetch(DIST + name, os.path.join(cache, name))
        signature = fetch(DIST + name + ".asc", manifest + ".asc")
        if subprocess.run(["gpgv", "--keyring", os.path.abspath(args.keyring), signature, manifest]).returncode:
            sys.exit("devtools-rust-list: the manifest is not signed by a key of the keyring")
        with open(manifest, "rb") as f:
            release = tomllib.load(f)

        rows, paths, installed, download = [], set(), 0, 0
        for package, target in ARCHIVES:
            d = release["pkg"][package]["target"][target]
            url, digest = d["xz_url"], d["xz_hash"]
            if not url.startswith(DIST):
                sys.exit("devtools-rust-list: unexpected address " + url)
            path = fetch(url, os.path.join(cache, digest + ".tar.xz"))
            with open(path, "rb") as f:
                if hashlib.file_digest(f, "sha256").hexdigest() != digest:
                    sys.exit("devtools-rust-list: %s is not the file of the manifest" % url)
            with tarfile.open(path, "r:xz") as tar:
                for member in tar:
                    if member.isdir() or not placed(member.name):
                        continue
                    if not member.isfile():
                        sys.exit("devtools-rust-list: %s is a link, which is not unpacked" % member.name)
                    if placed(member.name) in paths:
                        sys.exit("devtools-rust-list: two archives hold " + placed(member.name))
                    paths.add(placed(member.name))
                    installed += member.size
            download += os.path.getsize(path)
            rows.append("package %s-%s %s %d %s %s" % (package, target, args.version, os.path.getsize(path),
                                                       digest, url.removeprefix(DIST)))

        out = ["meoos-devtools-rust 1", "version " + args.version, "installed %d" % installed] + rows
        with open(args.o, "w", encoding="utf-8") as f:
            f.write("\n".join(out) + "\n")
        print("%s: %.1f MiB to download, %.1f MiB installed, %d files" % (
            args.o, download / 2**20, installed / 2**20, len(paths)))
    finally:
        if not args.cache:
            shutil.rmtree(cache, ignore_errors=True)


if __name__ == "__main__":
    main()
