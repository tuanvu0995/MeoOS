#!/bin/sh
# Host-side unit tests for sound: the mixer core in C (audio/mixer.c, resample.c, tone.c, watch.c), the kernel-free part
# of the device files (audio/dsp_core.c), the Intel HDA code without hardware (drivers/hda_codec.c, hda_out.c, hda_in.c, hda_hdmi.c, hda_ring.c,
# hda_policy.c), and in Rust the
# WAV reader and writer, the sound module for apps and the Voice Recorder's logic (rust/c3apps/src/wav.rs,
# audio.rs, recorder.rs). Usage: tools/audio-test.sh
# C: uses $HOSTCC if set, otherwise the first of cc, gcc, clang, gcc-<N> that can build a program here.
# Rust: uses $RUSTC if set, otherwise rustc from the PATH or from ~/.cargo/bin.
cd "$(dirname "$0")/.." || exit 1
. tools/hostsdk.sh
OUT=${TMPDIR:-/tmp}/c3os-audio-test.$$
trap 'rm -rf "$OUT" "$OUT.dSYM" "$OUT.log" "$OUT.wav"' EXIT
SRC="tests/host/test_audio.c audio/mixer.c audio/resample.c audio/tone.c audio/watch.c"
FLAGS="-std=c11 -O1 -Wall -Wextra -Werror -g -Isdk/include -Isdk/audio -Iinclude"
built=
for cc in $HOSTCC cc gcc clang $(ls /opt/homebrew/bin/gcc-[0-9]* /usr/local/bin/gcc-[0-9]* 2>/dev/null); do
    command -v "$cc" >/dev/null 2>&1 || continue
    # with the address and undefined-behavior sanitizers where the compiler has them
    if "$cc" $FLAGS -fsanitize=address,undefined $SRC -lm -o "$OUT" 2>/dev/null || "$cc" $FLAGS $SRC -lm -o "$OUT" 2>"$OUT.log"; then
        built=1
        break
    fi
done
if [ -z "$built" ]; then
    echo "no working host C compiler (set HOSTCC); last error:"; cat "$OUT.log" 2>/dev/null
    exit 2
fi
"$OUT" || exit 1
# the kernel-free part of /dev/dsp and /dev/mixer, with the compiler found above
"$cc" $FLAGS -fsanitize=address,undefined tests/host/test_dsp.c audio/dsp_core.c -o "$OUT" 2>/dev/null || "$cc" $FLAGS tests/host/test_dsp.c audio/dsp_core.c -o "$OUT" || exit 2
"$OUT" || exit 1

# the Intel HDA code without hardware (codec paths, output verbs, position arithmetic) against made-up codecs
"$cc" $FLAGS -Isdk/include -Iinclude -fsanitize=address,undefined tests/host/test_hda.c drivers/hda_codec.c drivers/hda_out.c drivers/hda_in.c drivers/hda_hdmi.c drivers/hda_guard.c drivers/hda_ring.c drivers/hda_policy.c -o "$OUT" 2>/dev/null || "$cc" $FLAGS tests/host/test_hda.c drivers/hda_codec.c drivers/hda_out.c drivers/hda_in.c drivers/hda_hdmi.c drivers/hda_guard.c drivers/hda_ring.c drivers/hda_policy.c -o "$OUT" || exit 2
"$OUT" || exit 1

# which output of the sound device is used
"$cc" $FLAGS -fsanitize=address,undefined tests/host/test_route.c audio/route.c -o "$OUT" 2>/dev/null || "$cc" $FLAGS tests/host/test_route.c audio/route.c -o "$OUT" || exit 2
"$OUT" || exit 1

RUSTC=${RUSTC:-$(command -v rustc || echo "$HOME/.cargo/bin/rustc")}
"$RUSTC" --edition 2021 --test -A dead_code tools/test_wav.rs -o "$OUT.wav" || exit 2
"$OUT.wav" --quiet || exit 1
# the Rust sound module against a stand-in for the device files, and the Voice Recorder's logic
for t in test_audio_rs test_recorder; do
    "$RUSTC" --edition 2021 --test -A dead_code tools/$t.rs -o "$OUT.wav" || exit 2
    "$OUT.wav" --quiet || exit 1
done
