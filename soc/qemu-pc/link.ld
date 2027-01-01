/* MeoOS - PC (x86-64). The image is linked at KERNEL_VMA (arch/x86_64/layout.h) and runs there whatever
 * physical address the boot loader chose. It has three parts, each a whole number of 4 KB pages, which the
 * MMU maps with their own rights (arch/x86_64/mmu.c):
 *   _start    .. _text_end   code                  read-only, executable
 *   _text_end .. _rx_end     constants and tables  read-only, never executable
 *   _rx_end   .. _end        data, .noinit, .bss   read/write, never executable
 * The heap is not behind the image: it is the largest free RAM range of the boot loader's memory map
 * (arch/x86_64/boot.c). */
ENTRY(_start)

PHDRS
{
  text   PT_LOAD FLAGS(5);              /* read, execute */
  rodata PT_LOAD FLAGS(4);              /* read */
  data   PT_LOAD FLAGS(6);              /* read, write */
}

SECTIONS
{
  . = 0xffffffff80000000;              /* KERNEL_VMA */

  .text :
  {
    _text_start = .;                    /* system code: gui/session.c accepts listeners from here only */
    KEEP(*(.text.entry))                /* PE header at offset 0; the Multiboot header must be in the first 8 KB */
    KEEP(*(.kexechdr))                  /* what another kernel reads before it starts this one (kexec.c) */
    *(.text .text.*)
    . = ALIGN(4096);
  } :text
  _text_end = .;

  /* a C function called "entry" lands in .text.entry too and pushes the headers off the start */
  ASSERT(_start == 0xffffffff80000000, "_start is not at the start of the image")

  .rodata :
  {
    *(EXCLUDE_FILE(*gfx_fontdata.c.o) .rodata EXCLUDE_FILE(*gfx_fontdata.c.o) .rodata.*)
    /* The Rust library is position independent and reaches C symbols through the GOT. In a static link the
     * table is final, so it is read-only data (and it must be inside the part the boot loader loads). */
    *(.got .got.plt)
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
    /* system calls register themselves with SYSCALL() (include/proc.h); the compiler aligns each entry of 16
     * bytes to 16, so the table has to start there too */
    . = ALIGN(16);
    __syscalls_start = .;
    KEEP(*(.syscalls))
    __syscalls_end = .;
    /* The read-only system image: the ELF files of the system apps, each on a page boundary so their code
     * can be mapped straight into a process (proc/exec.c), and the font atlas every app maps read-only. */
    . = ALIGN(4096);
    __sysimg_start = .;
    KEEP(*(.sysimg))
    . = ALIGN(4096);
    __sysimg_end = .;
    __fonts_start = .;
    *gfx_fontdata.c.o(.rodata .rodata.*)
    . = ALIGN(4096);
    __fonts_end = .;
  } :rodata
  _rx_end = .;

  .data : { *(.data .data.*) . = ALIGN(4096); } :data   /* the file is a whole number of pages (PE header) */
  _load_end = .;

  .noinit (NOLOAD) : { *(.noinit .noinit.*) . = ALIGN(16); } :data

  .bss (NOLOAD) :
  {
    . = ALIGN(16);
    _bss_start = .;
    *(.bss .bss.* COMMON)
    . = ALIGN(16);
    _bss_end = .;
  } :data

  _end = ALIGN(_bss_end, 4096);
  _pe_file_size = _load_end - _start;   /* for the PE header in start.S */
  _pe_image_size = _end - _start;
  _pe_bss_size = _end - _load_end;
  _heap_start = _end;                   /* only names the end of the image here, see platform_ram() */

  /DISCARD/ : { *(.eh_frame*) *(.comment) *(.note*) }
}
