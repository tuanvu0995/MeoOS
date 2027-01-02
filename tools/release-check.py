#!/usr/bin/env python3
"""Is this build fit to be released? (docs/development/testing.md, "Before a release")

    tools/release-check.py [--no-boot] BUILD

BUILD is a release build (no test switch, the release keys). Checked, in the kernel image and in every
program of the build:

  hooks   no test command, test program or test switch is in it
  keys    neither packages nor system updates trust a TEST key
  boot    ARM64: it starts, signs in and takes real input, and knows no test command
          (tools/inject-test.py --normal). A PC build is booted by tools/pc-boot-test.py instead.

--no-boot leaves out the boot, which needs QEMU. Exit status 0 only when everything passed."""
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
# text that only a test switch puts into a build: what it is, and the switch
TEST_MARKS = {
    b"test hook: ": "the shell commands of gui/test_hooks.c (TEST=1)",
    b"dropped=%u": "gtest inj (INPUT_INJECT_TEST)",
    b"chello": "the test program chello (TEST=1)",
    b"linktest": "the test program linktest (TEST=1)",
    b"proctest": "the command proctest (TESTS=1)",
    b"pollslot": "the command pollslot (TESTS=1)",
    b"sockrace": "the command sockrace (TESTS=1)",
    b"spawnprobe": "the test program spawnprobe (TESTS=1)",
    b"behaves as if the device took no more samples": "the command sndfault (TESTS=1)",
    b"sandboxdemo": "the sandbox probe (SANDBOX_DEMO=1)",
    b"dsptest": "the sound test program dsptest (TESTS=1)",
    b"COMPOSER_ROOT: a test image": "a program on the disk may compose (COMPOSER_ROOT=1)",
    b"COMPOSER_TEST_NOFLIP: a test kernel": "the GPU desktop starts without page flips (COMPOSER_TEST_NOFLIP=1)",
    b"TEST key - not for release": "packages are trusted by a TEST key (set PKG_PUBKEY)",
    b"the owner's SSH key may log in as root": "the installer carries an owner's key (SSH_KEY in an install build)",
}


def check(name, ok, detail=""):
    print("%s  %s%s" % ("PASS" if ok else "FAIL", name, "" if ok else ": " + detail))
    return ok


def main():
    arguments = [a for a in sys.argv[1:] if a != "--no-boot"]
    if len(arguments) != 1 or arguments[0].startswith("-"):
        sys.exit(__doc__)
    build = Path(arguments[0]).resolve()
    kernel = build / "c3os.elf"
    header = build / "gen/update_pubkey.h"
    if not kernel.is_file() or not header.is_file():
        sys.exit("release-check: no build in %s" % build)

    found = {}
    for path in [kernel, *sorted((build / "user/apps").glob("*.elf"))]:
        data = path.read_bytes()
        for mark, meaning in TEST_MARKS.items():
            if mark in data:
                found.setdefault(meaning, path.name)
    ok = check("no test hooks and no TEST package key", not found,
               "; ".join("%s in %s" % item for item in found.items()))
    ok &= check("system updates trust a release key", "AB_PUBKEY_IS_TEST 0" in header.read_text(),
                "the build trusts a TEST key (set UPDATE_PUBKEY)")

    run = lambda *command: subprocess.run([sys.executable, *command], cwd=ROOT).returncode == 0
    if "--no-boot" not in sys.argv and not (build / "c3os.bin").exists():
        ok &= check("boots, and knows no test command", run("tools/inject-test.py", str(build), "--normal"),
                    "see above")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
