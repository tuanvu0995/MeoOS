/* Stand-in for include/kernel.h in host-side tests of code that needs only the C basics from it (gui/gfx.c).
 * The test runner puts this directory before include/ on the include path. */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
