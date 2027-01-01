#!/bin/sh
# Host-side tests for the drawing library (sdk/gui/gfx.c): clipping on every edge and the fast paths against a
# per-pixel reference, as built for the kernel and for user space; then the vector loops of user space (sdk/user/lib/gfx_simd.c) against the same sums, with their
# speed, for this machine and, on a Mac with Rosetta, for x86-64 too; and the time of a desktop redraw both ways. Usage: tools/gfx-test.sh [tree]   (tree: another checkout whose sdk/gui/gfx.c to test)
# Uses $HOSTCC if set, otherwise the first of cc, gcc, clang, gcc-<N> that can build a program here.
cd "$(dirname "$0")/.." || exit 1
. tools/hostsdk.sh
TREE=${1:-.}
OUT=${TMPDIR:-/tmp}/c3os-gfx-test.$$
SRC="tests/host/test_gfx.c $TREE/sdk/gui/gfx.c $TREE/sdk/gui/gfx_fontdata.c"
# the tables of the other interface sizes, where the tree has them
[ -f "$TREE/gui/atlas_data.c" ] && SRC="$SRC $TREE/gui/atlas_data.c $TREE/lib/lzunpack.c"
FLAGS="-std=gnu11 -Wall -Wextra -g -O1 -Itests/host/stub -I$TREE/sdk/include -I$TREE/include"
for cc in $HOSTCC cc gcc clang $(ls /opt/homebrew/bin/gcc-[0-9]* /usr/local/bin/gcc-[0-9]* 2>/dev/null); do
    command -v "$cc" >/dev/null 2>&1 || continue
    # with the address and undefined-behavior sanitizers where the compiler has them
    if "$cc" $FLAGS -fsanitize=address,undefined $SRC -o "$OUT" 2>/dev/null || "$cc" $FLAGS $SRC -o "$OUT" 2>"$OUT.log"; then
        "$OUT"; r=$?
        SIMD="-std=gnu11 -Wall -Wextra -O2 -I$TREE/sdk/include -I$TREE/include tests/host/test_gfx_simd.c $TREE/sdk/user/lib/gfx_simd.c"
        if [ $r = 0 ] && [ -f "$TREE/sdk/user/lib/gfx_simd.c" ]; then
            echo "as built for user space:"
            "$cc" $FLAGS -DC3_USER $SRC $TREE/sdk/user/lib/gfx_simd.c -o "$OUT" && "$OUT" || r=1
            "$cc" $SIMD -o "$OUT" && "$OUT" || r=1
            if [ "$(uname -sm)" = "Darwin arm64" ] && "$cc" -arch x86_64 $SIMD -o "$OUT" 2>/dev/null && "$OUT" >/dev/null 2>&1; then
                echo "x86-64 (Rosetta):"; "$OUT" || r=1
            fi
        fi
        if [ $r = 0 ] && [ -f "$TREE/sdk/user/lib/gfx_simd.c" ]; then
            BENCH="-std=gnu11 -O2 -Itests/host/stub -I$TREE/sdk/include -I$TREE/include tests/host/bench_gfx_redraw.c $TREE/sdk/gui/gfx.c $TREE/sdk/gui/gfx_fontdata.c"
            [ -f "$TREE/gui/atlas_data.c" ] && BENCH="$BENCH $TREE/gui/atlas_data.c $TREE/lib/lzunpack.c"
            echo "desktop redraw, as for the kernel:"; "$cc" $BENCH -o "$OUT" && "$OUT"
            echo "desktop redraw, as for user space:"; "$cc" $BENCH -DC3_USER $TREE/sdk/user/lib/gfx_simd.c -o "$OUT" && "$OUT"
        fi
        rm -rf "$OUT" "$OUT.dSYM" "$OUT.log"
        exit $r
    fi
done
echo "no working host C compiler (set HOSTCC); last error:"; cat "$OUT.log" 2>/dev/null; rm -f "$OUT.log"
exit 2
