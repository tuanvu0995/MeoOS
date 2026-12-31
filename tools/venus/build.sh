#!/bin/sh
# Builds what a Vulkan program needs on MeoOS (docs/gpu-device.md) for ARM64 glibc: Mesa's Venus driver without
# LLVM, the replacement libdrm and the test programs (vktest, tri), laid out as files of a MeoOS disk.
# Usage: tools/venus/build.sh <toolchain dir> <sysroot dir> <mesa orig tarball> <work dir>
# The toolchain and sysroot are those of lara/tools/lara-engine.py. Mesa's build downloads venus-protocol.
# Result: <work dir>/tree
set -eu
src=$(cd "$(dirname "$0")" && pwd)
tools=$(cd "$1" && pwd)/root
sys=$(cd "$2" && pwd)/root
mesa=$3
mkdir -p "$4"
work=$(cd "$4" && pwd)
version=26.3.2
sum=a517285df253e605b5f5cb3ed600c2b2d44540e32ce46aa118d244bec89b103d
# the tarball: https://deb.debian.org/debian/pool/main/m/mesa/mesa_26.3.2.orig.tar.xz
lib=usr/lib/aarch64-linux-gnu
echo "$sum  $mesa" | sha256sum -c -
[ -d "$work/mesa-$version" ] || tar -xJf "$mesa" -C "$work"

export LD_LIBRARY_PATH="$tools/usr/lib/$(gcc -dumpmachine)" PATH="$tools/usr/bin:$PATH"
export PYTHONPATH="$tools/usr/lib/python3/dist-packages" M4="$tools/usr/bin/m4" BISON_PKGDATADIR="$tools/usr/share/bison"
gcc=$(ls "$tools"/usr/bin/aarch64-linux-gnu-gcc-[0-9]* | head -1)
gxx=$(ls "$tools"/usr/bin/aarch64-linux-gnu-g++-[0-9]* | head -1)
cat > "$work/cross.ini" <<INI
[binaries]
c = ['$gcc', '--sysroot=$sys']
cpp = ['$gxx', '--sysroot=$sys']
ar = '$tools/usr/bin/aarch64-linux-gnu-ar'
strip = '$tools/usr/bin/aarch64-linux-gnu-strip'
pkg-config = '$tools/usr/bin/pkgconf'
[built-in options]
c_link_args = ['-Wl,-rpath-link,$sys/$lib']
cpp_link_args = ['-Wl,-rpath-link,$sys/$lib']
[properties]
sys_root = '$sys'
pkg_config_libdir = ['$sys/$lib/pkgconfig', '$sys/usr/share/pkgconfig']
[host_machine]
system = 'linux'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'
INI
rm -rf "$work/build" "$work/out" "$work/tree"
python3 "$tools/usr/bin/meson" setup "$work/build" "$work/mesa-$version" --cross-file "$work/cross.ini" --prefix=/usr \
    --libdir=lib/aarch64-linux-gnu --buildtype=release -Dllvm=disabled -Dgallium-drivers= -Dvulkan-drivers=virtio \
    -Dplatforms= -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dgles1=disabled -Dgles2=disabled -Dopengl=false \
    -Dvideo-codecs= -Dvalgrind=disabled -Dlibunwind=disabled -Dlmsensors=disabled -Dxmlconfig=disabled \
    > "$work/setup.log" 2>&1 || { tail -30 "$work/setup.log"; exit 1; }
"$tools/usr/bin/ninja" -C "$work/build" -j "${JOBS:-4}" > "$work/ninja.log" 2>&1 ||
    { grep -m8 -A5 -E "error|FAILED" "$work/ninja.log"; exit 1; }
DESTDIR="$work/out" python3 "$tools/usr/bin/meson" install -C "$work/build" --strip > "$work/install.log" 2>&1

tree=$work/tree
mkdir -p "$tree/lib" "$tree/$lib" "$tree/data/apps/vktest" "$tree/data/apps/tri" "$tree/data/apps/composer"
"$gcc" --sysroot="$sys" -O2 -Wall -Wextra -Wno-unused-parameter -shared -fPIC -I"$sys/usr/include/libdrm" \
    -Wl,-soname,libdrm.so.2 -o "$tree/$lib/libdrm.so.2" "$src/libdrm.c"
"$gcc" --sysroot="$sys" -O2 -Wall -Wextra -Wno-missing-field-initializers -o "$tree/data/apps/vktest/app.elf" "$src/vktest.c" -lvulkan \
    -Wl,-rpath-link,"$sys/$lib"
"$gcc" --sysroot="$sys" -O2 -Wall -Wextra -Wno-missing-field-initializers -I"$src" -o "$tree/data/apps/tri/app.elf" \
    "$src/tri.c" -lvulkan -Wl,-rpath-link,"$sys/$lib"
"$gcc" --sysroot="$sys" -O2 -Wall -Wextra -Wno-missing-field-initializers -I"$src" -I"$src/../../include" \
    -o "$tree/data/apps/composer/app.elf" "$src/composer.c" -lvulkan -Wl,-rpath-link,"$sys/$lib"
cp -L "$sys/$lib/ld-linux-aarch64.so.1" "$tree/lib/"
for name in libc.so.6 libm.so.6 libz.so.1 libzstd.so.1 libvulkan.so.1; do cp -L "$sys/$lib/$name" "$tree/$lib/"; done
cp "$work/out/$lib/libvulkan_virtio.so" "$tree/$lib/"
# where the Vulkan loader looks by itself
icd=$tree/usr/share/vulkan/icd.d
mkdir -p "$icd"
printf '{"file_format_version":"1.0.1","ICD":{"library_path":"/%s/libvulkan_virtio.so","api_version":"1.4.0"}}\n' \
    "$lib" > "$icd/virtio_icd.json"
# every library that a file of the tree names has to be in the tree
for file in "$tree/data/apps/"*/app.elf "$tree/$lib/"*.so*; do
    "$tools/usr/bin/aarch64-linux-gnu-readelf" -d "$file" | sed -n 's/.*Shared library: \[\(.*\)\]/\1/p' |
    while read -r needed; do
        [ -e "$tree/$lib/$needed" ] || [ -e "$tree/lib/$needed" ] || { echo "missing: $needed for $file"; exit 1; }
    done
done
du -sh "$tree"
find "$tree" -type f | sed "s|$tree||"
