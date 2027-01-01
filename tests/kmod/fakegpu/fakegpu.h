/* The ioctls of the test driver fakegpu (tests/kmod/fakegpu/works.c and share.c), for user/tests too */
#ifndef FAKEGPU_H
#define FAKEGPU_H
#include <stdint.h>
#include "gpu_abi.h"

struct fakegpu_new { uint32_t handle, pages; uint64_t offset; };            /* out, in, out: for mmap() */
struct fakegpu_submit { uint32_t handle, syncobj; };                        /* in, in (0: none) */
struct fakegpu_timed { uint32_t handle, syncobj, ms, fails; };              /* share.c: all in */
struct fakegpu_none { uint32_t pad; };
#define FAKEGPU_NEW         GPU_IOWR(0x40, struct fakegpu_new)
#define FAKEGPU_SUBMIT      GPU_IOWR(0x41, struct fakegpu_submit)   /* work that never ends */
#define FAKEGPU_FAULT       GPU_IOWR(0x42, struct fakegpu_none)     /* takes the driver's lock, waits 1 s and faults */
#define FAKEGPU_LOCK        GPU_IOWR(0x43, struct fakegpu_none)     /* waits for the driver's lock; EIO once lost */
#define FAKEGPU_FAULT_MAP   GPU_IOWR(0x44, struct fakegpu_none)     /* the next mmap() faults, the core's locks held */
#define FAKEGPU_TIMED       GPU_IOWR(0x45, struct fakegpu_timed)    /* work that ends after 'ms', well or not */
#define FAKEGPU_DMA_AT      2048    /* where in each page the device writes; a program leaves this half alone */
#endif
