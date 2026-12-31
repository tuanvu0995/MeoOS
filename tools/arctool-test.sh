#!/bin/sh
# Host tests of the pure parts of the archive programs: command lines, paths and what the Archiver lists. Needs rustc only.
set -e
cd "$(dirname "$0")/.."
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
for file in rust/c3apps/src/arcpath.rs rust/c3apps/src/apps/arctool/args.rs \
    rust/c3apps/src/apps/archiver/listing.rs; do
    rustc --edition 2021 --test "$file" -o "$out/test"
    "$out/test" -q
done
