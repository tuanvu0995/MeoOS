#!/bin/sh
# Host tests of the interface sizes of the drawing library (tests/host/test_ui_scale.c, docs/graphics/ui-scale.md).
# Usage: tools/ui-scale-test.sh [folder]     folder: also write the sample pictures sheet-<percent>.ppm there
# Uses $HOSTCC if set, otherwise the first of cc, gcc, clang, gcc-<N> that can build a program here.
SHEETS=$1
[ -z "$SHEETS" ] || SHEETS=$(cd "$SHEETS" && pwd) || exit 2
cd "$(dirname "$0")/.." || exit 1
OUT=${TMPDIR:-/tmp}/c3os-ui-scale-test.$$
WSRC="tests/host/test_winscale.c gui/winscale.c sdk/gui/gfx.c sdk/gui/gfx_fontdata.c gui/atlas_data.c lib/lzunpack.c"
ART=$OUT.art.c
python3 tools/genappicons.py --plain "$ART" || exit 1
trap 'rm -f "$ART"' EXIT
SRC="tests/host/test_ui_scale.c sdk/gui/gfx.c sdk/gui/gfx_fontdata.c sdk/gui/icons12.c $ART sdk/lib/appicon.c gui/atlas_data.c lib/lzunpack.c"
FLAGS="-std=gnu11 -Wall -Wextra -g -O1 -Itests/host/stub -Isdk/include -Iinclude -Igui"
for cc in $HOSTCC cc gcc clang $(ls /opt/homebrew/bin/gcc-[0-9]* /usr/local/bin/gcc-[0-9]* 2>/dev/null); do
    command -v "$cc" >/dev/null 2>&1 || continue
    # with the address and undefined-behavior sanitizers where the compiler has them
    if "$cc" $FLAGS -fsanitize=address,undefined $SRC -o "$OUT" 2>/dev/null || "$cc" $FLAGS $SRC -o "$OUT" 2>"$OUT.log"; then
        "$OUT" $SHEETS; r=$?
        "$cc" $FLAGS $WSRC -o "$OUT.win" 2>"$OUT.log" && { "$OUT.win" || r=1; } || { cat "$OUT.log"; r=1; }
        rm -rf "$OUT.win" "$OUT.win.dSYM"
        rm -rf "$OUT" "$OUT.dSYM" "$OUT.log"
        exit $r
    fi
done
echo "no working host C compiler (set HOSTCC); last error:"; cat "$OUT.log" 2>/dev/null; rm -f "$OUT.log"
exit 2
