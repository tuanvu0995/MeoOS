/* Compiler and platform glue for lwIP */
#pragma once
#include "kernel.h"

#define BYTE_ORDER              LITTLE_ENDIAN
#define LWIP_NO_INTTYPES_H      0
#define LWIP_NO_UNISTD_H        1
#define LWIP_NO_LIMITS_H        0

typedef irq_state_t sys_prot_t;

/* errno of the socket calls: one per task (net/sys_arch.c). A single global one could be overwritten by another
 * task between a call and the test of its result, and the callers decide on it (would block? in progress?). */
int *net_errno_location(void);
#define errno (*net_errno_location())

#define LWIP_PLATFORM_DIAG(x)   do { kprintf x; } while (0)
#define LWIP_PLATFORM_ASSERT(x) do { kprintf("[lwip] assertion failed: %s\n", x); } while (0)
