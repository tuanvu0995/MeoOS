#!/bin/sh
# Prepare an Ubuntu x86-64 CI machine to build and test MeoOS (docs/development/ci.md): QEMU, the Rust toolchain, <arch>-elf
# toolchains and the sdk and senfs submodules. For a throw-away machine: it installs packages with sudo.
#     tools/ci/setup.sh amd64 [arm64]
set -eu
[ $# -gt 0 ] || { echo "usage: tools/ci/setup.sh amd64 [arm64]" >&2; exit 2; }
rust=${RUSTUP_TOOLCHAIN:-stable}
# ipxe-qemu: the network cards' ROMs, without which QEMU does not start a machine that has one; ffmpeg: the media
# of tests/cases/41_previews.py
packages="openssh-client ovmf ipxe-qemu ffmpeg ccache"
targets=""
toolchains=""
for arch in "$@"; do
    case $arch in
        amd64) packages="$packages qemu-system-x86"
               targets="$targets x86_64-unknown-none x86_64-unknown-linux-musl"
               toolchains="$toolchains x86_64" ;;
        arm64) packages="$packages qemu-system-arm gcc-aarch64-linux-gnu"
               targets="$targets aarch64-unknown-none-softfloat aarch64-unknown-none aarch64-unknown-linux-musl"
               toolchains="$toolchains aarch64" ;;
        *) echo "setup.sh: unknown architecture $arch" >&2; exit 2 ;;
    esac
done
sudo apt-get update -qq
sudo apt-get install -y -qq --no-install-recommends $packages
# shellcheck disable=SC2086
rustup toolchain install "$rust" --profile minimal --component rustfmt $(printf -- '--target %s ' $targets)
dir=${RUNNER_TEMP:-/tmp}/toolchain
for a in $toolchains; do tools/ci/elf-toolchain.sh "$a" "$dir"; done
git submodule update --init sdk senfs
if [ -n "${GITHUB_PATH:-}" ]; then echo "$dir" >> "$GITHUB_PATH"; else echo "add to PATH: $dir"; fi
