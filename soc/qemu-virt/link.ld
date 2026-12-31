/* MeoOS - QEMU virt (AArch64). RAM starts at 0x40000000; the first 2MB are left to QEMU (device tree).
 * The image starts on a 2MB boundary: code and read-only data fill whole 2MB blocks that the MMU maps
 * read-only (arch/arm64/start.S), everything after _rx_end is data, mapped non-executable. */
ENTRY(_start)

MEMORY
{
  ram (rwx) : ORIGIN = 0x40200000, LENGTH = 118M
}

SECTIONS
{
  .text :
  {
    _text_start = .;
    KEEP(*(.text.entry))
    . = ALIGN(2048);
    KEEP(*(.text.vectors))
    *(.text .text.*)
    . = ALIGN(16);
    _text_end = .;
  } > ram

  .rodata :
  {
    *(EXCLUDE_FILE(*gfx_fontdata.c.o) .rodata EXCLUDE_FILE(*gfx_fontdata.c.o) .rodata.*)
    /* tables that apps fill in with APP(), SERVICE() and HTTP_ROUTE() (see include/c3os.h) */
    . = ALIGN(8);
    __apps_start = .;
    KEEP(*(.apps))
    __apps_end = .;
    /* socket address families register themselves with SOCK_FAMILY() (include/sockfam.h) */
    __start_sockfam = .;
    KEEP(*(sockfam))
    __stop_sockfam = .;
    /* drivers describe themselves with DRIVER() (include/driver.h) */
    . = ALIGN(8);
    __start_drivers = .;
    KEEP(*(drivers))
    __stop_drivers = .;
    __http_routes_start = .;
    KEEP(*(.http_routes))
    __http_routes_end = .;
    /* system calls register themselves with SYSCALL() (include/proc.h) */
    __syscalls_start = .;
    KEEP(*(.syscalls))
    __syscalls_end = .;
    /* the font atlas every app maps read-only (proc/exec.c) */
    . = ALIGN(4096);
    __fonts_start = .;
    *gfx_fontdata.c.o(.rodata .rodata.*)
    . = ALIGN(4096);
    __fonts_end = .;
    . = ALIGN(16);
  } > ram

  /* The read-only system image: the ELF files of the system apps, each on a page boundary so their code can be
   * mapped straight into a process. In 2 MB blocks of its own: a system that was started from an A/B slot reads
   * the programs from the disk and gives these blocks to the page pool (proc/sysimg.c). */
  .sysimg :
  {
    . = ALIGN(0x200000);
    __sysimg_start = .;
    KEEP(*(.sysimg))
    . = ALIGN(0x200000);
    __sysimg_end = .;
  } > ram

  _rx_end = ALIGN(0x200000);

  .data _rx_end : { *(.data .data.*) . = ALIGN(16); _data_end = .; } > ram

  /* Data that must survive a reset (crash record, reset mark). It cannot live inside the image: QEMU writes
   * the whole loaded image again at a system reset, zero-filled parts included. So it gets the last 64 KB of
   * the first 2 MB block, which QEMU only uses for the device tree at its start, and it is kept out of the
   * loaded segments (DSECT: addresses are assigned, nothing is loaded or cleared). */
  .noinit 0x401F0000 (DSECT) : { *(.noinit .noinit.*) . = ALIGN(16); }
  ASSERT(SIZEOF(.noinit) <= 0x10000, ".noinit does not fit in its 64 KB")
  . = _data_end;


  .bss (NOLOAD) :
  {
    . = ALIGN(16);
    _bss_start = .;
    *(.bss .bss.* COMMON)
    . = ALIGN(16);
    _bss_end = .;
  } > ram

  _heap_start = ALIGN(_bss_end, 16);
  _ram_end = ORIGIN(ram) + LENGTH(ram);

  /DISCARD/ : { *(.eh_frame*) *(.comment) *(.note*) }
}
