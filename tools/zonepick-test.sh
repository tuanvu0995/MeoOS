#!/bin/sh
# Host test of the data behind the time zone picker (rust/c3apps/src/zonepick.rs) on the system's own table.
# Needs python3 and rustc.
cd "$(dirname "$0")/.." || exit 1
RUSTC=${RUSTC:-$( [ -x "$HOME/.cargo/bin/rustc" ] && echo "$HOME/.cargo/bin/rustc" || echo rustc )}
OUT=${TMPDIR:-/tmp}/c3os-zonepick.$$
mkdir -p "$OUT" || exit 2
# macOS: a compiler that cannot find the system library needs the SDK named
[ -z "$SDKROOT" ] && command -v xcrun >/dev/null 2>&1 && export SDKROOT="$(xcrun --sdk macosx --show-sdk-path)"
python3 tools/mktz.py -o "$OUT/tzdata.bin" && "$RUSTC" --edition 2021 -A dead_code tests/host/test_zonepick.rs -o "$OUT/t" && "$OUT/t" "$OUT/tzdata.bin"
r=$?
rm -rf "$OUT"
exit $r
