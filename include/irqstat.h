/* What interrupts the cores and what wakes them: per-core counters that are always on (kernel/irqstat.c).
 * Read them in /proc/interrupts, /proc/stat and /proc/wakeups, or with the shell command `wakeups`. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define IRQSTAT_LINES 128       /* interrupt numbers counted apart; higher ones share the last */

/* One interrupt on the calling core, from its interrupt handler. 'first': it is the one that brought the core
 * out of whatever it was doing, not one found pending behind it, so it counts as a wake-up of an idle core. */
void irqstat_count(unsigned line, bool first);

/* Totals of one core since boot; they wrap, so take differences */
uint32_t irqstat_hits(int cpu, unsigned line);      /* interrupts */
uint32_t irqstat_wakes(int cpu, unsigned line);     /* of those, the ones that found the core idle */

/* What is behind interrupt 'line' of this machine, for people to read; "" if the platform does not know.
 * Provided by the platform. */
void platform_irq_name(unsigned line, char *out, unsigned n);

/* The /proc files (fs/proc.c): they fill 'b' with at most 'max' bytes and return the length */
int irqstat_proc_interrupts(char *b, int max);
int irqstat_proc_stat(char *b, int max);
int irqstat_proc_wakeups(char *b, int max);

/* Sizes that hold those files whole */
#define IRQSTAT_PROC_LINES   64                             /* interrupt lines a machine has in use, at most */
#define IRQSTAT_PROC_SIZE    (IRQSTAT_PROC_LINES * (64 + MAX_CPUS * 11))
#define IRQSTAT_STAT_SIZE    (256 + MAX_CPUS * 96 + IRQSTAT_LINES * 11)
#define IRQSTAT_WAKEUPS_SIZE (IRQSTAT_PROC_SIZE + MAX_SLOTS * 80)
