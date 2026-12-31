/* chip.h. The decoding follows Linux i915 v6.12 (NOTICE.md): gt/intel_sseu.c (gen12_sseu_info_init) and
 * gt/intel_gt_clock_utils.c (gen11_read_clock_frequency). */
#include <stddef.h>
#include "chip.h"

#define ALL_ONES                0xffffffffu
#define SLICES                  0xffu           /* of slice_enable; Gen12 LP has one, bit 0 */
#define DSS                     0x3fu           /* six dual subslices at most */
#define EU_PAIRS                0xffu           /* eight pairs of execution units in each */
#define CTC_FROM_OVERRIDE       (1u << 0)
#define RPM_CRYSTAL(v)          ((v) >> 3 & 7)
#define RPM_CTC_SHIFT(v)        ((v) >> 1 & 3)
#define OVERRIDE_DIVIDER(v)     ((v) & 0x3ff)
#define OVERRIDE_DENOMINATOR(v) ((v) >> 12 & 0xf)

/* 0: cannot be worked out */
static uint32_t timestamp_hz(const struct igd_chip_regs *regs)
{
    if (regs->ctc_mode & CTC_FROM_OVERRIDE) {
        uint32_t v = regs->timestamp_override;
        if (!v || v == ALL_ONES) return 0;
        return (OVERRIDE_DIVIDER(v) + 1) * 1000000u + 1000000u / (OVERRIDE_DENOMINATOR(v) + 1);
    }
    static const uint32_t crystal[] = { 24000000, 19200000, 38400000, 25000000 };
    uint32_t n = RPM_CRYSTAL(regs->rpm_config0);
    if (regs->rpm_config0 == ALL_ONES || n >= sizeof(crystal) / sizeof(crystal[0])) return 0;
    return crystal[n] >> (3 - RPM_CTC_SHIFT(regs->rpm_config0));
}

bool igd_chip_from_regs(struct igd_gpu_info *info, const struct igd_chip_regs *regs)
{
    if (regs->eu_disable == ALL_ONES || regs->slice_enable == ALL_ONES || regs->dss_enable == ALL_ONES ||
        regs->ctc_mode == ALL_ONES)
        return false;
    uint32_t pairs = ~regs->eu_disable & EU_PAIRS, dss = regs->dss_enable & DSS, hz = timestamp_hz(regs);
    if ((regs->slice_enable & SLICES) != 1 || !dss || !pairs || !hz) return false;
    uint16_t eus = 0;
    for (int i = 0; i < 8; i++)
        if (pairs & 1u << i) eus |= 3u << 2 * i;
    info->subslices = (uint8_t)dss;
    info->eus = eus;
    info->cs_timestamp_hz = hz;
    return true;
}

/* What the chip's registers held on real machines. Which units a chip has fused off may differ between two
 * chips of one device id; the counts do not. */
static const struct {
    uint16_t device_id;
    struct igd_chip_regs regs;
} known[] = {
    /* UHD 730 of a Core i5-11400, revision 4, 2026-12-26: 2 dual subslices of 12 units, 12 MHz */
    { 0x4c8b, { .eu_disable = 0x88, .slice_enable = 0x1, .dss_enable = 0x3, .ctc_mode = 0x4,
                .rpm_config0 = 0x80000004, .timestamp_override = 0x14017 } },
};

bool igd_chip_from_table(struct igd_gpu_info *info)
{
    for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++)
        if (known[i].device_id == info->device_id) return igd_chip_from_regs(info, &known[i].regs);
    return false;
}
