#!/bin/sh
# Host test of the queues behind AF_UNIX sockets (proc/unix_core.c), with the address and undefined behaviour
# checkers of the host compiler.
set -e
cd "$(dirname "$0")/.."
. tools/hostsdk.sh
CC=${CC:-cc}
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
$CC -Wall -Wextra -g -fsanitize=address,undefined -Iproc tools/test_unix.c proc/unix_core.c -o "$out/unix"
"$out/unix"
