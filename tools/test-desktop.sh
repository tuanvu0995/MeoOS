#!/bin/sh
# Host unit tests for the desktop's shortcuts, icon positions and picture scaling (rust/c3apps/src/desktop,
# docs/ui/desktop.md). Needs rustc for the host. Usage: tools/test-desktop.sh
set -e
cd "$(dirname "$0")/.."
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
RUSTC=${RUSTC:-$(command -v rustc || echo "$HOME/.cargo/bin/rustc")}
. tools/hostsdk.sh
"$RUSTC" --edition 2021 --test -O -A dead_code tools/test_desktop.rs -o "$out/desktop"
"$out/desktop" --quiet
