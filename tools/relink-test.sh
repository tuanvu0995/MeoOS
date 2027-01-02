#!/bin/sh
# Check that a change in the C library reaches every program in the image and in an app package: cargo does
# not track the library itself (docs/development/build.md). The source file that is changed is put back at the end; its
# copy and the build log stay in the build directory.
#
#   tools/relink-test.sh [build directory]      (default: build-relink)
set -e
cd "$(dirname "$0")/.."
BUILD=${1:-build-relink}
SOURCE=sdk/user/lib/start.c
MARK=c3-relink-probe
mkdir -p "$BUILD"
saved=$BUILD/relink-test.saved
log=$BUILD/relink-test.log
cp "$SOURCE" "$saved"
# only when it differs: a newer time alone would make the next build compile the library again
trap 'cmp -s "$saved" "$SOURCE" || cp "$saved" "$SOURCE"' EXIT
trap 'exit 1' INT TERM HUP

build() {
    { make SOC=qemu-virt BUILD="$BUILD" && make SOC=qemu-virt BUILD="$BUILD" pkg APP=hello-pkg; } >"$log" 2>&1 ||
        { tail -30 "$log"; exit 1; }
}
programs() {
    # pdfrender is built with Rust's std against musl, not against the C library (user/user.mk, STD_APPS)
    ls "$BUILD"/user/apps/*.elf "$BUILD"/pkgs/target/*/release/hello-pkg | grep -v '/pdfrender\.elf$'
}
# $1: what is expected, "with" or "without" the mark; $2: when
expect() {
    for file in $(programs) "$BUILD"/c3os.elf; do
        if grep -q "$MARK" "$file"; then found=with; else found=without; fi
        [ "$found" = "$1" ] || { echo "FAIL: $file is $found the change, expected $1 ($2)"; exit 1; }
    done
    echo "ok: $(programs | wc -l | tr -d ' ') programs and the image are $1 the change ($2)"
}

build
expect without "first build"
awk -v mark="$MARK" '{ print }
    /^void __c3_start\(/ { getline; print; print "    { static volatile const char probe[] = \"" mark "\"; (void)probe[0]; }" }' \
    "$saved" >"$SOURCE"
grep -q "$MARK" "$SOURCE" || { echo "FAIL: could not change $SOURCE"; exit 1; }
build
expect with "after the C library changed"
cp "$saved" "$SOURCE"
build
expect without "after it was put back"

# Nothing changed: nothing may be compiled or linked again.
before=$(cksum "$BUILD"/c3os.elf $(programs))
build
if grep -q Compiling "$log"; then echo "FAIL: a build without changes compiled:"; grep Compiling "$log"; exit 1; fi
[ "$before" = "$(cksum "$BUILD"/c3os.elf $(programs))" ] || { echo "FAIL: a build without changes made other files"; exit 1; }
echo "ok: a build without changes compiles nothing"
