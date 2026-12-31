#!/bin/sh
# Build the ARM64 image and run the shell command tests in QEMU (needs qemu-system-aarch64 and python3).
# Usage: tests/shell-commands.sh [arguments of tests/shell-commands.py]
set -e
cd "$(dirname "$0")/.."
make BUILD=build-arm64 >/dev/null
exec python3 tests/shell-commands.py --kernel build-arm64/c3os.elf "$@"
