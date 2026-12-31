/* A driver module before tools/kmod.py: all sections of a kind in one (used with "ld -r") */
SECTIONS
{
  .text 0 : { *(.text .text.*) }
  .rodata 0 : {
    *(.rodata .rodata.*)
    /* its commands (APP_DEFINE() in include/c3os.h), for commands_register() */
    . = ALIGN(8);
    kmod_apps_start = .;
    *(.apps)
    kmod_apps_end = .;
  }
  .data 0 : { *(.data .data.*) }
  .bss 0 : { *(.bss .bss.* COMMON) }
  /DISCARD/ : { *(.eh_frame*) *(.comment) *(.note*) }
}
