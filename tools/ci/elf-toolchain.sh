#!/bin/sh
# Make a bare-metal <arch>-elf toolchain out of the distribution's Linux GCC, for build machines such as CI that
# have no <arch>-elf cross compiler to install (docs/development/ci.md).
#     tools/ci/elf-toolchain.sh x86_64|aarch64 <dir>      then put <dir> on PATH
set -eu
usage="usage: tools/ci/elf-toolchain.sh x86_64|aarch64 <dir>"
arch=${1:?$usage}
dir=${2:?$usage}
mkdir -p "$dir/freestanding-$arch"
dir=$(cd "$dir" && pwd)
for tool in addr2line ar as ld nm objcopy objdump ranlib readelf size strip; do
    ln -sf "$(command -v "$arch-linux-gnu-$tool")" "$dir/$arch-elf-$tool"
done
# The compiler's own headers only, none of the host's C library. Its limits.h includes the next one, so an
# empty one follows it. -U: code must not take this for a Linux program.
: > "$dir/freestanding-$arch/limits.h"
gcc=$(command -v "$arch-linux-gnu-gcc")
cat > "$dir/$arch-elf-gcc" <<WRAPPER
#!/bin/sh
exec $gcc -nostdinc -isystem $($gcc -print-file-name=include) -idirafter $dir/freestanding-$arch \\
    -std=gnu2x -U__linux__ -U__linux -Ulinux "\$@"
WRAPPER
chmod +x "$dir/$arch-elf-gcc"
