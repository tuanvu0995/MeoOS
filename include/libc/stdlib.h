#pragma once
#include <stddef.h>
int   atoi(const char *s);
void *malloc(size_t n);
void *calloc(size_t n, size_t size);
void *realloc(void *p, size_t size);
void  free(void *p);
void  abort(void) __attribute__((noreturn));
