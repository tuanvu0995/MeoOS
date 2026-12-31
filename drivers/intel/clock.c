/* clock.h. Fields and units: Linux i915 v6.12, gt/intel_rps.c and gt/intel_gt_regs.h (NOTICE.md); RP_STATE_CAP and
 * the limit reasons also in Intel's Rocket Lake datasheet, volume 2 (document 636761, sections 3.3.16 and 3.3.29). */
#include <string.h>
#include "clock.h"

#define UNITS_PER_CAP   3u              /* 50 MHz of the capability register in units of 50/3 MHz */
#define UNITS_MAX       0x1ffu          /* what the request's field holds */

bool igd_clock_range_of(uint32_t cap, struct igd_clock_range *r)
{
    memset(r, 0, sizeof(*r));
    uint32_t rp0 = (cap & 0xff) * UNITS_PER_CAP, rp1 = (cap >> 8 & 0xff) * UNITS_PER_CAP;
    uint32_t rpn = (cap >> 16 & 0xff) * UNITS_PER_CAP;
    if (cap == 0xffffffffu || !rpn || rpn > rp1 || rp1 > rp0 || rp0 > UNITS_MAX) return false;
    *r = (struct igd_clock_range){ rpn, rp1, rp0 };
    return true;
}

uint32_t igd_clock_mhz(uint32_t units) { return (units * 50 + 1) / 3; }
uint32_t igd_clock_actual(uint32_t status) { return status == 0xffffffffu ? 0 : status >> 11 & UNITS_MAX; }
uint32_t igd_clock_requested(uint32_t request) { return request == 0xffffffffu ? 0 : request >> 23; }
uint32_t igd_clock_request_value(uint32_t units) { return units << 23; }

uint32_t igd_clock_ring_mhz(uint32_t sa) { return sa == 0xffffffffu ? 0 : (sa >> 24) * 100; }

uint32_t igd_clock_memory_mhz(uint32_t sa)
{
    if (sa == 0xffffffffu) return 0;
    uint32_t ratio = sa >> 2 & 0xff;
    return sa & 1u << 10 ? ratio * 100 : ratio * 400 / 3;       /* the reference of QCLK: 100 or 133.33 MHz */
}

bool igd_clock_in_rc6(uint32_t core) { return core != 0xffffffffu && (core & 7) == 3; }

static void widen(uint32_t *min, uint32_t *max, uint32_t v)
{
    if (!v) return;
    if (!*min || v < *min) *min = v;
    if (v > *max) *max = v;
}

void igd_clock_sample(struct igd_clock_stats *s, const struct igd_clock_reading *r)
{
    uint32_t actual = igd_clock_actual(r->status);
    if (s->samples) s->rc6_us += (uint64_t)(uint32_t)(r->rc6_time - s->rc6_last) * 128 / 100;
    s->rc6_last = r->rc6_time;
    if (igd_clock_in_rc6(r->core)) s->in_rc6++;
    widen(&s->ring_min, &s->ring_max, igd_clock_ring_mhz(r->sa));
    widen(&s->memory_min, &s->memory_max, igd_clock_memory_mhz(r->sa));
    s->samples++;
    if (actual) s->awake++;
    s->actual_sum += actual;
    widen(&s->actual_min, &s->actual_max, actual);
    widen(&s->request_min, &s->request_max, igd_clock_requested(r->request));
    if (r->limits != 0xffffffffu) s->limits |= r->limits;
}

const char *igd_clock_limit_names(uint32_t bits, char *out, size_t n)
{
    static const char *const name[] = { "PROCHOT", "thermal", "DDR-power", "PECI-power", NULL, "RATL", "VR-hot",
                                        "VR-TDC", "EDP", NULL, "PL1", "PL2", "inefficient", "max-turbo", "min-power" };
    size_t at = 0;
    for (unsigned i = 0; i < sizeof(name) / sizeof(*name); i++) {
        if (!(bits >> i & 1) || !name[i]) continue;
        for (const char *p = at ? " " : ""; *p && at + 1 < n; p++) out[at++] = *p;
        for (const char *p = name[i]; *p && at + 1 < n; p++) out[at++] = *p;
    }
    if (n) out[at] = 0;
    return at ? out : "none";
}
