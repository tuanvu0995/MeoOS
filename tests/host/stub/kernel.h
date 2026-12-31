/* Stand-in for include/kernel.h when a kernel source file is compiled for the host-side tests: only the
 * standard definitions the tested files use. */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
int kprintf(const char *fmt, ...);
