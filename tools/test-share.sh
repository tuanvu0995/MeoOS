#!/bin/sh
# Host unit tests of folder sharing: the server's HTTP, Digest and WebDAV code, the MD5 the kernel shares with it
# and the QR encoder. Needs a host C compiler and rustc. Usage: tools/test-share.sh
set -e
cd "$(dirname "$0")/.."
. tools/hostsdk.sh
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
CC=${CC:-cc}
RUSTC=${RUSTC:-$(command -v rustc || echo "$HOME/.cargo/bin/rustc")}
$CC -O1 -Isdk/include -Iinclude -c sdk/lib/md5.c -o "$out/md5.o"
"$RUSTC" --edition 2021 --test -A dead_code tools/test_share.rs -C link-arg="$out/md5.o" -o "$out/share"
"$out/share" -q
