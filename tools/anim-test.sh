#!/bin/sh
# Host-side tests for the window transitions (gui/anim.c, gui/winanim.c): curves, timing, reversal, input rules,
# pictures; and for the places of window pictures (gui/winlayers.c).
# Usage: tools/anim-test.sh
# Uses $HOSTCC if set, otherwise the first of cc, gcc, clang, gcc-<N> that can build a program here.
cd "$(dirname "$0")/.." || exit 1
. tools/hostsdk.sh
OUT=${TMPDIR:-/tmp}/c3os-anim-test.$$
SRC="tests/host/test_anim.c gui/anim.c gui/winanim.c gui/winlayers.c"
FLAGS="-std=gnu11 -Wall -Wextra -g -O1 -Itests/host/stub -Isdk/include -Iinclude -Igui"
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
