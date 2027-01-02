/* What the engine back end does to the GPU happens behind the guard of include/igd_guard.h, in normal or guarded mode;
 * as the first command experiment did (docs/graphics/intel-render-design.md, "The first experiment"). */
#pragma once
#include "execlists.h"

/* The only batch this experiment runs, built by the kernel in every file's address space; the program's own batch
 * is checked and bound as usual but not executed (igd_render_fixed_batch()). MI_STORE_DWORD_IMM of IGD_TEST_VALUE
 * to IGD_TEST_TARGET, then MI_BATCH_BUFFER_END. user/tests/gpurender.c uses the same target and value. */
#define IGD_TEST_BATCH_AT   0x400000000000ull
#define IGD_TEST_TARGET     0x200000u
#define IGD_TEST_VALUE      0x5e2005e2u
#define IGD_TEST_BATCH      { 0x10000002u, IGD_TEST_TARGET, 0, IGD_TEST_VALUE, 0x05000000u }

/* IGD_LOST_RESTART=1, for test kernels: a lost GPU restarts the machine after IGD_GUARD_RESTART_MS. Otherwise the
 * machine stays up, the user is told, and it restarts by itself only if the GPU is not quiet. */
#ifndef IGD_LOST_RESTART
#define IGD_LOST_RESTART    0
#endif
#define IGD_LOST_CHECK_MS   5000u           /* between two looks at a lost GPU */
#define IGD_LOST_SYNC_MS    30000u          /* a flush of the filesystem is waited for this long */

/* The engine to give the driver in place of 'real', which is that of 'e' */
const struct igd_engine *igd_render_guard(struct igd_execlists *e, const struct igd_engine *real);
/* Normal mode from the start, without the flush of a switch: at boot, before anything has used the GPU */
void igd_render_guard_boot_normal(void);
/* Leave the guard's pauses and holds, or come back to them. -EBUSY while the engines are taken. */
int igd_render_guard_normal(bool on);
bool igd_render_guard_is_normal(void);
/* Who may submit besides root and the composer (normal mode only for either): nobody at boot. Whoever turns it on
 * has seen the tests of this machine pass. */
void igd_render_guard_programs(bool on);
bool igd_render_guard_has_programs(void);
/* Something stops the GPU before a kexec (igd_execlists_shutdown()): kexec is then refused only for a lost GPU */
void igd_render_guard_stoppable(bool on);
/* struct igd_mem.invalidate, guarded */
void igd_render_guard_invalidate(void *ctx, uint64_t pml4);
