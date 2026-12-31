/* QEMU virt (ARM64): the platform's constants for A/B system images (see include/ab.h) */
#pragma once
#define AB_IMG_TARGET   "qemu-virt-arm64"
#define AB_LOAD_ADDR    0x40200000u     /* start of the system image's RAM (soc/qemu-virt/link.ld) */
#define AB_HANDOFF_ADDR 0x401ff000u     /* struct ab_handoff: last page of the first 2 MB RAM block, below the image */
