#!/bin/sh
# Lays out what a Vulkan program needs on MeoOS amd64 with the Intel driver (docs/graphics/vulkan-package.md): Mesa's ANV,
# libdrm, the test programs (tools/venus/vktest.c, tri.c, wsitest.c and compute.c) and the glibc libraries, as files of a
# MeoOS disk. tools/venus/package.py --arch x86_64 makes packages of them.
#
#   tools/anv/build.sh <mesa install dir> <work dir> [libvk_triangle.a]
#
# The third argument adds vk-triangle (rust/pkg-samples/vk-triangle), whose Rust library is built where cargo is:
#   RUSTFLAGS="-C relocation-model=static" cargo build --release --locked --target x86_64-unknown-none \
#       --manifest-path rust/pkg-samples/vk-triangle/Cargo.toml
#
# Runs on a Debian trixie with the amd64 cross toolchain (crossbuild-essential-amd64) and the amd64 packages
# libc6-dev libdrm-dev libvulkan-dev libvulkan1 libstdc++6 libgcc-s1 zlib1g libzstd1. <mesa install dir> holds usr/ of an amd64 ANV
# build of Mesa 26.3.2 (meson: -Dvulkan-drivers=intel, no gallium drivers, no platforms,
# -Dshader-cache-max-size=32M: Mesa's own limit is 1 GB). Result: <work dir>/tree
set -eu
src=$(cd "$(dirname "$0")" && pwd)
venus=$src/../venus
mesa=$(cd "$1" && pwd)
mkdir -p "$2"
tree=$(cd "$2" && pwd)/tree
cc=x86_64-linux-gnu-gcc
lib=usr/lib/x86_64-linux-gnu
installed=/data/apps/meo-vulkan/lib         # where the package puts the libraries, and what programs are linked to

rm -rf "$tree"
mkdir -p "$tree/lib" "$tree/$lib" "$tree/licenses" "$tree/data/apps/vktest" "$tree/data/apps/tri" \
    "$tree/data/apps/wsitest" "$tree/data/apps/vkcompute"
cp "$mesa/usr/lib/libvulkan_intel.so" "$tree/$lib/"
"$src/../../sdk/tools/libdrm/build.sh" "$tree/$lib/libdrm.so.2" $cc
# the window-system layer between the loader and ANV, which is built without a window system of its own
$cc -O2 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -shared -fPIC -fvisibility=hidden \
    -I"$venus" -I"$src/../../sdk/tools/venus" -I"$src/../../sdk/include" -I"$src/../../include" -Wl,-soname,libVkLayer_meoos_wsi.so \
    -o "$tree/$lib/libVkLayer_meoos_wsi.so" "$venus/wsi.c" -lpthread
for name in vktest tri wsitest vkcompute; do
    source=$name
    [ $name != vkcompute ] || source=compute       # compute.c, with compute.comp beside it
    $cc -O2 -Wall -Wextra -Wno-missing-field-initializers -no-pie -I"$venus" -I"$src/../../sdk/tools/venus" -I"$src/../../sdk/include" -I"$src/../../include" -I"$mesa/usr/include" \
        -Wl,--dynamic-linker=$installed/ld-linux-x86-64.so.2 -Wl,--disable-new-dtags -Wl,-rpath,$installed \
        -o "$tree/data/apps/$name/app.elf" "$venus/$source.c" -L/$lib -lvulkan -lpthread
done
# the test of libdrm, which it is linked to as any program is
mkdir -p "$tree/data/apps/drmtest"
$cc -O2 -Wall -Wextra -no-pie -I"$src/../../sdk/third_party/libdrm" -I"$src/../../sdk/third_party/libdrm/include/drm" \
    -Wl,--dynamic-linker=$installed/ld-linux-x86-64.so.2 -Wl,--disable-new-dtags -Wl,-rpath,$installed \
    -o "$tree/data/apps/drmtest/app.elf" "$src/../../sdk/tools/libdrm/drmtest.c" "$tree/$lib/libdrm.so.2"
# The GPU composer. tools/venus/package.py puts it in meo-vulkan as libexec/composer, which is what a system starts
# (docs/graphics/gpu-compositor.md); a test image (COMPOSER_ROOT=1) also takes this file, copied by hand to /data/composer/.
mkdir -p "$tree/data/composer"
$cc -O2 -Wall -Wextra -Wno-missing-field-initializers -no-pie -I"$venus" -I"$src/../../sdk/tools/venus" -I"$src/../../sdk/include" -I"$src/../../include" -I"$mesa/usr/include" \
    -Wl,--dynamic-linker=$installed/ld-linux-x86-64.so.2 -Wl,--disable-new-dtags -Wl,-rpath,$installed \
    -o "$tree/data/composer/composer" "$venus/composer.c" -L/$lib -lvulkan
x86_64-linux-gnu-strip "$tree/data/composer/composer"
chmod 755 "$tree/data/composer" "$tree/data/composer/composer"
if [ -n "${3:-}" ]; then
    mkdir -p "$tree/data/apps/vk-triangle"
    $cc -O2 -Wall -Wextra -Wno-missing-field-initializers -no-pie -I"$venus" -I"$src/../../sdk/tools/venus" -I"$src/../../sdk/include" -I"$src/../../include" -I"$mesa/usr/include" \
        -Wl,--dynamic-linker=$installed/ld-linux-x86-64.so.2 -Wl,--disable-new-dtags -Wl,-rpath,$installed \
        -Wl,-z,noexecstack -o "$tree/data/apps/vk-triangle/app.elf" "$src/../../sdk/rust/meovk/glibc.c" "$3" \
        -L/$lib -lvulkan -lpthread
fi
x86_64-linux-gnu-strip "$tree/$lib/libdrm.so.2" "$tree/$lib/libVkLayer_meoos_wsi.so" "$tree/data/apps/"*/app.elf

cp -L /$lib/ld-linux-x86-64.so.2 "$tree/lib/"
for name in libc.so.6 libm.so.6 libz.so.1 libzstd.so.1 libstdc++.so.6 libgcc_s.so.1 libvulkan.so.1; do
    cp -L "/$lib/$name" "$tree/$lib/"
done
: > "$tree/licenses/VERSIONS.txt"
for pkg in libc6 libstdc++6 libgcc-s1 zlib1g libzstd1 libvulkan1; do
    dpkg-query -W -f '${Package} ${Version} (source ${source:Package} ${source:Version})\n' "$pkg:amd64" \
        >> "$tree/licenses/VERSIONS.txt"
    cp -L "/usr/share/doc/$pkg/copyright" "$tree/licenses/$pkg.txt"
done
# every library that a file of the tree names has to be in the tree
for file in "$tree/data/apps/"*/app.elf "$tree/data/composer/composer" "$tree/$lib/"*.so*; do
    x86_64-linux-gnu-readelf -d "$file" | sed -n 's/.*Shared library: \[\(.*\)\]/\1/p' | while read -r needed; do
        [ -e "$tree/$lib/$needed" ] || [ -e "$tree/lib/$needed" ] || { echo "missing: $needed for $file"; exit 1; }
    done
done
du -sh "$tree"
find "$tree" -type f | sed "s|$tree||"
