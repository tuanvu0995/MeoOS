#!/usr/bin/env python3
"""Send an approved kernel to a running MeoOS and start it (docs/kernel/kexec.md).

    tools/kexec-send.py --approved <list> --key <private key> [--port N] <host> <c3os.bin>

The list is the auditor's: one kernel per line, "SHA-256 commit date". A kernel whose SHA-256 is not in it is
not sent. This tool only reads the list. MEOOS_APPROVED in the environment names it too."""
import argparse, hashlib, os, subprocess, sys


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--approved", default=os.environ.get("MEOOS_APPROVED"))
    ap.add_argument("--key", required=True)
    ap.add_argument("--port", type=int, default=22)
    ap.add_argument("host")
    ap.add_argument("kernel")
    a = ap.parse_args()
    if not a.approved or not os.path.isfile(a.approved):
        sys.exit("kexec-send: refused: no list of approved kernels (--approved)")
    with open(a.kernel, "rb") as f:
        data = f.read()
    digest = hashlib.sha256(data).hexdigest()
    with open(a.approved) as f:
        approved = {line.split()[0].lower() for line in f if line.strip() and not line.startswith("#")}
    if digest not in approved:
        sys.exit(f"kexec-send: refused: {digest} is not an approved kernel")
    common = ["-i", a.key, "-o", "IdentitiesOnly=yes"] + os.environ.get("MEOOS_SSH_OPTIONS", "").split()
    subprocess.run(["scp", "-O", "-q", "-P", str(a.port), *common, a.kernel, f"root@{a.host}:/root/kexec.bin"], check=True)
    r = subprocess.run(["ssh", "-p", str(a.port), *common, f"root@{a.host}", f"kexec -d /root/kexec.bin {digest}"],
                       capture_output=True, text=True)
    print(r.stdout.strip() or r.stderr.strip())
    sys.exit(0 if "confirmed, starting it" in r.stdout else 1)


if __name__ == "__main__":
    main()
