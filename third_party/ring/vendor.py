#!/usr/bin/env python3
"""Rebuild this directory from the published ring crate: the files an ARM64 or amd64 build needs, plus one build patch.

    python3 third_party/ring/vendor.py

The crate is downloaded from crates.io and must match SHA256. Left out: tests, benchmarks' data and the
pre-generated assembly of other processors and formats. No source file of the library is changed; build.rs gets PATCH, which
must apply exactly once, and Cargo.toml gets LINTS. To move to a new version: change VERSION and SHA256, run this script, set the same
version in rust/c3https/Cargo.toml if rustls needs it, rebuild and run tools/https-test.py.
"""
import hashlib
import io
import shutil
import sys
import tarfile
import urllib.request
from pathlib import Path

VERSION = "0.17.14"
SHA256 = "a4689e6c2294d81e88dc6261c768b63bc4fcdb852be6d1352498b114f61383b7"
URL = f"https://static.crates.io/crates/ring/ring-{VERSION}.crate"
HERE = Path(__file__).resolve().parent
KEEP = ("Cargo.toml", "build.rs", "LICENSE", "LICENSE-BoringSSL", "LICENSE-other-bits", "README.md",
        "crypto/", "include/", "src/", "third_party/", "pregenerated/")
# ring ships ARM64 assembly in the Linux (ELF) form but builds it only for operating systems it knows, while its
# Rust code calls it on every ARM64 target (https://github.com/briansmith/ring/issues/1793). SenOS programs are
# built for aarch64-unknown-none, whose calling convention is the same.
PATCH = (
    """const ASM_TARGETS: &[AsmTarget] = &[
""",
    """const ASM_TARGETS: &[AsmTarget] = &[
    // SenOS patch (third_party/ring/vendor.py): bare-metal ARM64 uses the same ELF assembly as Linux.
    AsmTarget {
        oss: &["none"],
        arch: AARCH64,
        perlasm_format: "linux64",
    },
""")


# Cargo hides the warnings of a crate from crates.io but shows those of a directory, and SenOS builds without
# warnings. This one is about style, in a compiler newer than the release.
LINTS = """
[lints.rust]
# SenOS (third_party/ring/vendor.py)
mismatched_lifetime_syntaxes = "allow"
"""


def wanted(path):
    if path.startswith("pregenerated/") and path.endswith((".S", ".asm", ".o")):
        return path.endswith("-linux64.S") or ("x86_64" in path and path.endswith("-elf.S"))
    return any(path.startswith(k) if k.endswith("/") else path == k for k in KEEP)


def main():
    request = urllib.request.Request(URL, headers={"User-Agent": "vendor-script"})
    crate = urllib.request.urlopen(request).read()
    found = hashlib.sha256(crate).hexdigest()
    if found != SHA256:
        sys.exit(f"ring {VERSION} has SHA-256 {found}, expected {SHA256}")
    for entry in HERE.iterdir():
        if entry.name not in ("vendor.py", "README.senos"):
            shutil.rmtree(entry) if entry.is_dir() else entry.unlink()
    count = 0
    with tarfile.open(fileobj=io.BytesIO(crate)) as tar:
        for member in tar.getmembers():
            path = member.name.split("/", 1)[1]
            if member.isfile() and ".." not in path.split("/") and wanted(path):
                target = HERE / path
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes(tar.extractfile(member).read())
                count += 1
    build = HERE / "build.rs"
    text = build.read_text()
    if text.count(PATCH[0]) != 1:
        sys.exit("build.rs changed upstream: the patch does not apply")
    build.write_text(text.replace(PATCH[0], PATCH[1]))
    manifest = HERE / "Cargo.toml"
    manifest.write_text(manifest.read_text() + LINTS)
    print(f"{count} files")


if __name__ == "__main__":
    main()
