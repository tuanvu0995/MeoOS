/* What protects the machine while the GPU is at work (IGD_GUARD=1, part of every IGD_RENDER=1 build;
 * docs/graphics/intel-render-design.md, "What protects the machine"): writes to the boot stick are held, a deadline restarts a
 * machine whose experiment is stuck, and a GPU that may still use memory keeps kexec out. Every hook does nothing in a build without IGD_GUARD=1. */
#pragma once
#include <stdint.h>
#include <stdbool.h>

#define IGD_GUARD_SOFT_MS       45000u          /* then the experiment skips to its clean-up */
#define IGD_GUARD_STUCK_MS      60000u          /* without a new step: the machine is reset */
#define IGD_GUARD_RESTART_MS    60000u          /* after a failed clean-up, to fetch the log */

#if defined(IGD_GUARD) && IGD_GUARD
/* drivers/intel/igd_guard.c */
void igd_guard_arm(void);
void igd_guard_step(void);                      /* progress: the reset moves away */
void igd_guard_last_resort(uint32_t ms);        /* reset in ms whatever happens: nothing moves or disarms it */
void igd_guard_disarm(void);
bool igd_guard_late(void);                      /* past the soft limit */
bool igd_guard_armed(void);
void igd_guard_tick(void);                      /* from interrupts and lock spins: takes no lock */
void igd_guard_hold(bool on);
bool igd_guard_writes_held(void);
void igd_guard_wait_writes(void);               /* task context, holding no lock of the filesystem */
void igd_guard_gpu_unsafe(bool unsafe);
void igd_guard_gpu_lost(void);                  /* until the restart, whatever igd_guard_gpu_unsafe() says; a plain store */
bool igd_guard_caller_is_root(void);            /* the task that asks for a submission */
bool igd_guard_kexec_refused(void);
/* drivers/intel/igd_guard_pc.c: what needs the rest of the kernel */
bool igd_guard_flush(void);                     /* everything onto the stick; writes go on afterwards */
bool igd_guard_quiesce(void);                   /* everything onto the stick, then hold the writes */
void igd_guard_release(void);
void igd_guard_watch(void);                     /* keep every core's timer on, so that one sees the deadline */
void igd_guard_screen(bool show);               /* the kernel log on the screen, over the desktop */
void igd_guard_restart(void);                   /* an orderly restart through the firmware, never kexec */
void igd_guard_notify(const char *title, const char *body);     /* to the user: it stays until it is closed */
#else
static inline void igd_guard_tick(void) { }
static inline bool igd_guard_armed(void) { return false; }
static inline bool igd_guard_writes_held(void) { return false; }
static inline void igd_guard_wait_writes(void) { }
static inline bool igd_guard_kexec_refused(void) { return false; }
#endif
