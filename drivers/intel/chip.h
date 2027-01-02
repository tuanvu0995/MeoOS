/* Where the chip's figures in struct igd_gpu_info come from: the fuse and clock registers, or, while no driver
 * reads them, the values read once from the one chip they are known for (docs/graphics/intel-render-design.md, "What the
 * chip is"). Arithmetic only: no register is read here. */
#pragma once
#include <stdbool.h>
#include "render.h"

/* The registers the figures come from. The first four answer only while the GT domain is awake (forcewake),
 * ctc_mode too; rpm_config0 and timestamp_override always answer. */
struct igd_chip_regs {
    uint32_t eu_disable;                /* 0x9134: bit n set: execution units 2n and 2n+1 are fused off */
    uint32_t slice_enable;              /* 0x9138 */
    uint32_t dss_enable;                /* 0x913C: bit n: dual subslice n is there */
    uint32_t ctc_mode;                  /* 0xA26C: where the timestamp counts from */
    uint32_t rpm_config0;               /* 0x0D00: the crystal and the divider of the timestamp */
    uint32_t timestamp_override;        /* 0x44074: the reference when ctc_mode says so */
};

/* Fill subslices, eus and cs_timestamp_hz. False, and nothing changed, when the values cannot be those of a
 * Gen12 LP chip (a sleeping domain reads as 0, a lost device as all ones). */
bool igd_chip_from_regs(struct igd_gpu_info *info, const struct igd_chip_regs *regs);

/* Fill the same three for info->device_id from the table. False, and nothing changed, for a device not in it. */
bool igd_chip_from_table(struct igd_gpu_info *info);
