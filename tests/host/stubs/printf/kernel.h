/* Stand-in for include/kernel.h for the host test of lib/printf.c: only what the formatter declares and uses. */
#pragma once
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef void (*putc_fn)(void *ctx, char c);
void kvfmt(putc_fn put, void *ctx, const char *fmt, va_list ap);
int  ksnprintf(char *buf, size_t n, const char *fmt, ...);
