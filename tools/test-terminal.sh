#!/bin/sh
# Host unit tests for the Terminal's screen model and parser (rust/c3apps/src/apps/terminal_vt.rs), with the
# width table of sdk/lib/utf8.c. Needs a host C compiler and rustc. Usage: tools/test-terminal.sh
set -e
cd "$(dirname "$0")/.."
. tools/hostsdk.sh
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
CC=${CC:-cc}
RUSTC=${RUSTC:-$(command -v rustc || echo "$HOME/.cargo/bin/rustc")}
$CC -Wall -Wextra -Isdk/include -Iinclude -c sdk/lib/utf8.c -o "$out/utf8.o"
ar rcs "$out/libutf8.a" "$out/utf8.o"
"$RUSTC" --edition 2021 --test -A dead_code -L "$out" -l static=utf8 tools/test_terminal.rs -o "$out/terminal"
"$out/terminal" --quiet
