/* The part of <string.h> that Opus uses, for targets without a C library. The functions come from the C library
 * for apps (user/lib, lib/string.c). See ../README.c3os. */
#pragma once
#include <stddef.h>

void *memcpy(void *dst, const void *src, size_t n);
void *memmove(void *dst, const void *src, size_t n);
void *memset(void *dst, int c, size_t n);
