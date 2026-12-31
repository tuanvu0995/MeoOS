/* The part of <stdlib.h> that Opus uses, for targets without a C library. The allocator functions are only named
 * by functions SenOS does not call (opus_decoder_create): the caller owns the decoder's memory. */
#pragma once
#include <stddef.h>

static inline void *malloc(size_t n)
{
    (void)n;
    return NULL;
}

static inline void *realloc(void *p, size_t n)
{
    (void)p;
    (void)n;
    return NULL;
}

static inline void free(void *p)
{
    (void)p;
}

static inline int abs(int x)
{
    return x < 0 ? -x : x;
}
