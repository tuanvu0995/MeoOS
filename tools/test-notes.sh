#!/bin/sh
# Host unit tests for the note store (rust/c3apps/src/notestore) and for what the Notes apps decide without
# drawing (rust/c3apps/src/notestate), and for the login items (rust/c3apps/src/loginitems); docs/apps/notes.md.
# Needs rustc for the host. Usage: tools/test-notes.sh
set -e
cd "$(dirname "$0")/.."
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
RUSTC=${RUSTC:-$(command -v rustc || echo "$HOME/.cargo/bin/rustc")}
. tools/hostsdk.sh
"$RUSTC" --edition 2021 --test -A dead_code tools/test_notestore.rs -o "$out/notestore"
"$out/notestore" --quiet
"$RUSTC" --edition 2021 --test -A dead_code tools/test_notesapp.rs -o "$out/notesapp"
"$out/notesapp" --quiet notestate
"$out/notesapp" --quiet loginitems
