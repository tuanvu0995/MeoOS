#!/bin/sh
# Host unit tests for the pure logic of the Clock app (rust/c3apps/src/clock): time texts, start marks,
# stopwatch, timer, alarm rules, the data file. Needs rustc. Usage: tools/clock-test.sh
set -e
cd "$(dirname "$0")/.."
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
RUSTC=${RUSTC:-$(command -v rustc || echo "$HOME/.cargo/bin/rustc")}
"$RUSTC" --edition 2021 --test -D warnings -A dead_code tests/host/test_clocklogic.rs -o "$out/clock-logic"
"$out/clock-logic" --quiet
