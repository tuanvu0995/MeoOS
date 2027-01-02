#!/usr/bin/env python3
"""Warn when source changed and the page that describes it did not.

    tools/docmap.py <base> [<head>]   compare <head> (default: the working tree) with where it left <base>
    tools/docmap.py --check           check the table: pages exist, every top-level source folder has a row

The only source is the table "Which page describes which source" in docs/development/coding-style.md. Warnings exit 0;
--check exits 1 on a broken table. Needs git and Python 3.
"""
import fnmatch
import os
import re
import subprocess
import sys

TABLE = "docs/development/coding-style.md"


def git(*args):
    done = subprocess.run(["git", *args], capture_output=True, text=True)
    if done.returncode:
        sys.exit("docmap: " + done.stderr.strip())
    return done.stdout.split("\n")[:-1]


def table():
    """[(pattern, [page paths from the top of the tree])]"""
    text = open(TABLE, encoding="utf-8").read()
    block = text.split("<!-- doc-map begin -->")[1].split("<!-- doc-map end -->")[0]
    rows = []
    for line in block.splitlines():
        m = re.match(r"\| `([^`]+)` \| (.*) \|$", line)
        if m:
            pages = [os.path.normpath(os.path.join(os.path.dirname(TABLE), p)) for p in re.findall(r"\]\(([^)]+)\)", m.group(2))]
            rows.append((m.group(1), pages))
    return rows


def row_of(path, rows):
    """The longest pattern that matches: a folder ends in '/', '*' matches anything."""
    found = [r for r in rows if path == r[0] or fnmatch.fnmatch(path, r[0] + "*" if r[0].endswith("/") else r[0])]
    return max(found, key=lambda r: len(r[0]), default=None)


def check(rows):
    bad = ["no such page: " + p for _, pages in rows for p in pages if not os.path.exists(p)]
    tops = sorted({f.split("/")[0] + "/" for f in git("ls-files") if "/" in f} - {"docs/"})
    bad += ["no row for folder " + t for t in tops if not any(pattern == t for pattern, _ in rows)
            and not all(row_of(f, rows) for f in git("ls-files", t))]
    print("\n".join(bad) if bad else "docmap: the table matches the tree")
    print("no page yet: " + ", ".join(pattern for pattern, pages in rows if not pages))
    return 1 if bad else 0


def main():
    args = sys.argv[1:]
    if not 1 <= len(args) <= 2:
        sys.exit(__doc__)
    os.chdir(git("rev-parse", "--show-toplevel")[0])
    rows = table()
    if args == ["--check"]:
        sys.exit(check(rows))
    fork = git("merge-base", args[0], args[1] if len(args) > 1 else "HEAD")[0]
    changed = git("diff", "--name-only", "--no-renames", fork, *args[1:])
    missing = {}
    for path in changed:
        row = row_of(path, rows)
        if row and row[1] and not set(row[1]) & set(changed):
            missing.setdefault(row[0], (row[1], []))[1].append(path)
    for pattern, (pages, files) in missing.items():
        more = " and %d more" % (len(files) - 3) if len(files) > 3 else ""
        print("warning: %s changed (%s%s), but not %s" % (pattern, ", ".join(files[:3]), more, " or ".join(pages)))
    print("docmap: %d changed files, %d warnings" % (len(changed), len(missing)))


if __name__ == "__main__":
    main()
