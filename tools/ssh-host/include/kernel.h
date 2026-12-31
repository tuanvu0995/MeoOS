/* Stand-in for the kernel's kernel.h when the SSH library (lib/ssh/) is built as a program on another
 * system for testing (tools/ssh-host/). The library takes only the string functions from it. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>
