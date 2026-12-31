/* lzunpack.c - unpacks what tools/atlaspack.py packed (the format is described there). */
#include "lzunpack.h"

bool lz_unpack(const uint8_t *in, size_t n, uint8_t *out, size_t size)
{
    size_t i = 0, o = 0;
    while (i < n) {
        uint8_t t = in[i++];
        if (t < 0x80) {                                 /* literal bytes */
            size_t len = t + 1u;
            if (len > n - i || len > size - o) return false;
            while (len--) out[o++] = in[i++];
        } else {                                        /* a copy of bytes already written */
            size_t len = (t & 0x7fu) + 3;
            if (n - i < 2) return false;
            size_t distance = in[i] | (size_t)in[i + 1] << 8;
            i += 2;
            if (!distance || distance > o || len > size - o) return false;
            for (; len--; o++) out[o] = out[o - distance];    /* byte by byte: the ranges may overlap */
        }
    }
    return o == size;
}
