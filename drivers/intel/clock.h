/* The GT clock: how the clock registers read, and what a set of samples says (docs/graphics/intel-render-design.md, "The GT
 * clock"). Pure functions; execlists.c reads the registers (engine_regs.h).
 *
 * The chip counts clocks in units of 50/3 MHz in requests and status, and in units of 50 MHz in its capability
 * register; everything here is in the former. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The clocks the chip reports: RPn (lowest) <= RP1 (sustained) <= RP0 (highest) */
struct igd_clock_range { uint32_t rpn, rp1, rp0; };

/* One look at the registers. A register of the GT domain reads 0 while that sleeps. */
struct igd_clock_reading {
    uint32_t cap;           /* RP_STATE_CAP */
    uint32_t status;        /* RPSTAT1 */
    uint32_t request;       /* RPNSWREQ */
    uint32_t control;       /* RP_CONTROL */
    uint32_t limits;        /* GT0_PERF_LIMIT_REASONS: status in the low half, what has happened in the high half */
    uint32_t core;          /* GT_CORE_STATUS */
    uint32_t rc6_time;      /* GT_GFX_RC6 */
    uint32_t rc_control;    /* RC_CONTROL */
    uint32_t sa;            /* SA_PERF_STATUS, the low half */
    bool lost;              /* the GPU was lost: request, control and rc_control were not read, and are 0 */
};

/* What a run of samples has seen. Zero it first. A clock of 0 was not readable and is not counted. */
struct igd_clock_stats {
    uint32_t samples, awake;                /* all, and those with a readable actual clock */
    uint32_t actual_min, actual_max;
    uint32_t request_min, request_max;
    uint64_t actual_sum;
    uint32_t limits;                        /* every bit that any sample had */
    uint32_t ring_min, ring_max;            /* MHz */
    uint32_t memory_min, memory_max;        /* MHz, of the DDR QCLK */
    uint32_t in_rc6;                        /* samples that found the GT in RC6 */
    uint32_t rc6_last;                      /* the counter at the last sample */
    uint64_t rc6_us;                        /* time in RC6 between the first sample and the last */
};

/* False: the register reads 0 or all ones, or its three figures are not in order; 'r' is then zeroed */
bool igd_clock_range_of(uint32_t cap, struct igd_clock_range *r);
uint32_t igd_clock_mhz(uint32_t units);
uint32_t igd_clock_actual(uint32_t status);
uint32_t igd_clock_requested(uint32_t request);
uint32_t igd_clock_request_value(uint32_t units);
/* The ring and memory clocks in MHz, with the usual 100 MHz reference; 0: not readable */
uint32_t igd_clock_ring_mhz(uint32_t sa);
uint32_t igd_clock_memory_mhz(uint32_t sa);
bool igd_clock_in_rc6(uint32_t core);
void igd_clock_sample(struct igd_clock_stats *s, const struct igd_clock_reading *r);
/* The names of the limits in 'bits' (the status half), or "none", into 'out' */
const char *igd_clock_limit_names(uint32_t bits, char *out, size_t n);
