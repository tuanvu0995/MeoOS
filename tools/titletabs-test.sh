#!/bin/sh
# Host test of the tabs in the title bar (sdk/rust/meokit/src/titletabs.rs). Needs rustc.
cd "$(dirname "$0")/.." || exit 1
RUSTC=${RUSTC:-$( [ -x "$HOME/.cargo/bin/rustc" ] && echo "$HOME/.cargo/bin/rustc" || echo rustc )}
OUT=${TMPDIR:-/tmp}/c3os-titletabs.$$
mkdir -p "$OUT" || exit 2
. tools/hostsdk.sh
"$RUSTC" --edition 2021 -D warnings -A dead_code --test tests/host/test_titletabs.rs -o "$OUT/t" && "$OUT/t"
r=$?
rm -rf "$OUT"
exit $r
