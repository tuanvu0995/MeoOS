/* The time zone table of the system image: the bytes tools/mktz.py builds from third_party/tzdata
 * (docs/apps/clock.md), linked in as read-only data. tzdata.bin is made by the top-level Makefile in
 * $(BUILD)/gen, which is on the include path. Read it through tz_builtin() (lib/tz_builtin.c).
 * No instructions here: the same file serves every architecture. */
    .section .rodata.tz_data, "a"
    .balign 4
    .globl tz_data
    .globl tz_data_end
tz_data:
    .incbin "tzdata.bin"
tz_data_end:
