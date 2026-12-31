#!/bin/sh
# The test programs of tools/glibc-test.py, built on a Linux computer that has a C and C++ compiler for x86-64
# with glibc. TREE already holds the dynamic loader, libc and what the programs of a distribution need at the
# paths they ask for them; this adds these programs to TREE/ladder and the C++ libraries beside libc.
#   tools/glibc/build.sh TREE [PREFIX]          PREFIX: of the compilers, default x86_64-linux-gnu-
set -e
tree=$1
prefix=${2-x86_64-linux-gnu-}
src=$(dirname "$0")
[ -d "$tree/ladder" ] || { echo "no $tree/ladder" >&2; exit 1; }
"${prefix}gcc" -O2 -Wall -pthread "$src/threads.c" -o "$tree/ladder/threads"
"${prefix}gcc" -O2 -Wall -pthread "$src/start.c" -o "$tree/ladder/start"
"${prefix}gcc" -O2 -Wall -pthread "$src/dl.c" -o "$tree/ladder/dl"
"${prefix}gcc" -O2 -Wall -fPIC -shared "$src/plugin.c" -o "$tree/lib/glibc-test-plugin.so"
"${prefix}g++" -O2 -Wall -pthread "$src/cxx.cpp" -o "$tree/ladder/cxx"
for lib in libstdc++.so.6 libm.so.6 libgcc_s.so.1; do
    cp -L "$("${prefix}g++" -print-file-name=$lib)" "$tree/lib/x86_64-linux-gnu/$lib"
done
