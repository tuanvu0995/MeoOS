#!/bin/sh
# Host unit tests for the Trash (docs/system/trash.md): the put side the system call is built from
# (lib/trashinfo.c), the Rust module apps use (rust/c3apps/src/trash) and what Files
# says about it (rust/c3apps/src/trash_rules.rs).
# Needs a host C compiler and rustc. Usage: tools/test-trash.sh
set -e
cd "$(dirname "$0")/.."
. tools/hostsdk.sh
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
CC=${CC:-cc}
RUSTC=${RUSTC:-$(command -v rustc || echo "$HOME/.cargo/bin/rustc")}
# On macOS the linker needs an SDK; ask for the default one when none is set.
# One command per line: with "a && b" a failing compile would not stop the script (set -e ignores it).
$CC -Wall -Wextra -Isdk/include -Iinclude tools/test_trashinfo.c lib/trashinfo.c -o "$out/trashinfo"
"$out/trashinfo"
"$RUSTC" --edition 2021 --test -A dead_code tools/test_trash.rs -o "$out/trash"
"$out/trash" --quiet
"$RUSTC" --edition 2021 --test -A dead_code tools/test_trash_rules.rs -o "$out/rules"
"$out/rules" --quiet
