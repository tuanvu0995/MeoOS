#!/bin/sh
# Host-side unit tests for the permission sandbox core (sdk/kernel/sandbox_core.c). Usage: tools/sandbox-test.sh
# Uses $HOSTCC if set, otherwise the first of cc, gcc, clang, gcc-<N> that can build a program here.
cd "$(dirname "$0")/.." || exit 1
. tools/hostsdk.sh
OUT=${TMPDIR:-/tmp}/c3os-sandbox-test.$$
SRC="tests/host/test_sandbox.c sdk/kernel/sandbox_core.c"
FLAGS="-std=c11 -Wall -Wextra -Werror -g -Isdk/include -Iinclude"
for cc in $HOSTCC cc gcc clang $(ls /opt/homebrew/bin/gcc-[0-9]* /usr/local/bin/gcc-[0-9]* 2>/dev/null); do
    command -v "$cc" >/dev/null 2>&1 || continue
    # with the address and undefined-behavior sanitizers where the compiler has them
    if "$cc" $FLAGS -fsanitize=address,undefined $SRC -o "$OUT" 2>/dev/null || "$cc" $FLAGS $SRC -o "$OUT" 2>"$OUT.log"; then
        "$OUT"; r=$?
        rm -rf "$OUT" "$OUT.dSYM" "$OUT.log"
        exit $r
    fi
done
echo "no working host C compiler (set HOSTCC); last error:"; cat "$OUT.log" 2>/dev/null; rm -f "$OUT.log"
exit 2
