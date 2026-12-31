/* TEST STUB: the register accessors of arch/<arch>/arch.h for the build machine; see kernel.h in this directory */
#pragma once
#include <stdint.h>
static inline uint32_t mmio_read32(uintptr_t a) { return *(volatile uint32_t *)a; }
static inline void mmio_write32(uintptr_t a, uint32_t v) { *(volatile uint32_t *)a = v; }
