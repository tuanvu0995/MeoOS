/* A changed driver for tools/module-qemu-test.py: the driver as it is (VARIANT_SOURCE, set by tools/kmod.mk
 * from the directory the test is in), with another start function around it. Only the module is compiled; the kernel it goes to stays the same file. */
#pragma once
#include "driver.h"
#include "kernel.h"
#pragma push_macro("DRIVER")
#undef DRIVER
#define DRIVER(id, kind, order, fn, devices) static bool (*const real_start)(void) = fn
#include VARIANT_SOURCE
#pragma pop_macro("DRIVER")
