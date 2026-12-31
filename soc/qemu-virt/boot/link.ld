/* MeoOS stage loader for QEMU virt (AArch64). Started by QEMU (-kernel c3boot.elf) in place of a ROM
 * boot loader. It lives in the 8 MB above the system image's RAM (soc/qemu-virt/link.ld ends at
 * 0x47800000), so loading a system slot to 0x40200000 never overwrites it. */
ENTRY(_start)

MEMORY
{
  ram (rwx) : ORIGIN = 0x47800000, LENGTH = 8M
}

SECTIONS
{
  .text : { KEEP(*(.text.entry)) *(.text .text.*) } > ram
  .rodata : { *(.rodata .rodata.*) . = ALIGN(16); } > ram
  .data : { *(.data .data.*) . = ALIGN(16); } > ram
  .bss (NOLOAD) :
  {
    . = ALIGN(16);
    _bss_start = .;
    *(.bss .bss.* COMMON)
    . = ALIGN(16);
    _bss_end = .;
  } > ram
  . = ALIGN(16);
  . += 0x10000;
  _stack_top = .;

  /DISCARD/ : { *(.eh_frame*) *(.comment) *(.note*) }
}
