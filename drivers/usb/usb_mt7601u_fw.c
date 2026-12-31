/* The chip's firmware, mt7601u.bin from linux-firmware (licence and SHA-256 in third_party/firmware), carried by
 * this driver so that only a system with the dongle loads it. No instructions: the same file serves every
 * architecture. */
#include "usb_mt7601u.h"

__asm__(".section .rodata.mtu_firmware, \"a\"\n"
        ".balign 4\n"
        ".globl mtu_firmware\n"
        "mtu_firmware:\n"
        ".incbin \"third_party/firmware/mt7601u.bin\"\n"
        ".globl mtu_firmware_end\n"
        "mtu_firmware_end:\n"
        ".previous\n");
