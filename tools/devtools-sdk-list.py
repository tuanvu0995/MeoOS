#!/usr/bin/env python3
"""Make the pinned entry of the App SDK of the developer tools (docs/packages/developer-tools.md): which commit of
https://github.com/tuanvu0995/meoos-sdk `devtools install sdk` downloads.

    python3 tools/devtools-sdk-list.py [--commit <sha>] [-o devtools/sdk.list]

The commit is by default the one the sdk/ submodule is at, so that the installed SDK is the one this system is
built from. Needs Python 3 and the network."""
import argparse, hashlib, io, os, subprocess, sys, tarfile, urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DIST = "https://codeload.github.com/tuanvu0995/meoos-sdk/tar.gz/"


def main():
    ap = argparse.ArgumentParser(add_help=False)
    ap.add_argument("--commit")
    ap.add_argument("-o", default=os.path.join(ROOT, "devtools", "sdk.list"))
    args = ap.parse_args()
    commit = args.commit or subprocess.check_output(["git", "-C", ROOT, "rev-parse", "HEAD:sdk"], text=True).strip()
    with urllib.request.urlopen(DIST + commit) as got:
        data = got.read()
    with tarfile.open(fileobj=io.BytesIO(data), mode="r:gz") as tar:
        files = [m for m in tar.getmembers() if m.isfile()]
        if not any(m.name.split("/", 1)[-1] == "meoapp" for m in files):
            sys.exit("devtools-sdk-list: the archive has no meoapp")
    installed = sum(m.size for m in files)
    out = ["meoos-devtools-sdk 1", "version " + commit[:12], "commit " + commit, "installed %d" % installed,
           "package meoos-sdk %s %d %s meoos-sdk-%s.tar.gz"
           % (commit[:12], len(data), hashlib.sha256(data).hexdigest(), commit[:12])]
    with open(args.o, "w", encoding="utf-8") as f:
        f.write("\n".join(out) + "\n")
    print("%s: %d bytes to download, %d installed, %d files" % (args.o, len(data), installed, len(files)))


if __name__ == "__main__":
    main()
