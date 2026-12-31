#!/usr/bin/env python3
"""Copy an ELF64 file and set p_align of its PT_LOAD headers. For the loader's test programs (user/user.mk).

usage: tools/elf-align.py <in> <out> <alignment>

A linker given a very large -z max-page-size pads the file to that size. The loader only needs the header to ask."""
import struct
import sys

with open(sys.argv[1], "rb") as f:
    elf = bytearray(f.read())
phoff, = struct.unpack_from("<Q", elf, 32)
phnum, = struct.unpack_from("<H", elf, 56)
for at in range(phoff, phoff + 56 * phnum, 56):
    if struct.unpack_from("<I", elf, at)[0] == 1:       # PT_LOAD; p_align is its last field
        struct.pack_into("<Q", elf, at + 48, int(sys.argv[3], 0))
with open(sys.argv[2], "wb") as f:
    f.write(elf)
