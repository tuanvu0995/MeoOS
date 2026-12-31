/* MeoOS - x86-64 entry point (Multiboot, 32-bit protected mode -> long mode), trap stubs and context switch */

#include "layout.h"

#define MB_MAGIC 0x1BADB002
#define MB_FLAGS 0x00010003             /* align modules, want memory info, the address fields below are valid */
/* The image is linked in the upper half but a Multiboot loader runs it at MB_LOAD with paging off: until the
 * kernel's page tables are in use, every address is written as "where this symbol is in physical memory". */
#define PA(sym) ((sym) - KERNEL_VMA + MB_LOAD)

/* ---- The start of the image is a PE/COFF header: UEFI firmware loads c3os.bin as an application
 * (\EFI\BOOT\BOOTX64.EFI) and calls efi_entry. To a Multiboot loader the same bytes are just the start of
 * the flat binary; it finds its own header a little further on. Fields are offsets from _start (RVAs): the
 * file is laid out exactly like the image in memory. The sizes come from the linker script.
 *   headers     one page
 *   .reloc      one page with an empty relocation block: the image contains no absolute address the
 *               firmware would have to fix, but some firmware only loads "relocatable" images
 *   .text       everything else: code, data, and .bss as memory beyond the end of the file ---- */
#define RVA(sym) ((sym) - _start)

    .section .text.entry, "ax"
    .global _start
_start:
    .ascii  "MZ"
    .balign 4
    .code32
mb_header:
    /* Multiboot 1 header with load addresses ("a.out kludge"): the loader takes the flat binary c3os.bin,
     * so no 32-bit ELF is needed. QEMU (-kernel) and GRUB both accept it. */
    .long   MB_MAGIC, MB_FLAGS, -(MB_MAGIC + MB_FLAGS)
    .long   PA(mb_header)               /* header_addr */
    .long   PA(_start)                  /* load_addr */
    .long   PA(_load_end)               /* load_end_addr */
    .long   PA(_bss_end)                /* bss_end_addr */
    .long   PA(boot32)                  /* entry_addr */
    .org    _start + 0x3c
    .long   RVA(pe_header)
pe_header:
    .ascii  "PE\0\0"
    .word   0x8664                      /* machine: x86-64 */
    .word   2                           /* sections */
    .long   0, 0, 0                     /* time stamp, symbol table, symbols */
    .word   pe_sections - pe_optional
    .word   0x0206                      /* executable, line numbers and debug information stripped */
pe_optional:
    .word   0x020b                      /* PE32+ */
    .byte   0, 0
    .long   _pe_file_size - 0x2000      /* size of code */
    .long   0x1000                      /* size of initialised data (.reloc) */
    .long   _pe_bss_size                /* size of uninitialised data */
    .long   RVA(efi_entry)
    .long   0x2000                      /* base of code */
    .quad   0                           /* preferred image base: none, the image runs anywhere */
    .long   0x1000, 0x1000              /* section alignment, file alignment */
    .word   0, 0, 0, 0, 0, 0            /* OS, image and subsystem versions */
    .long   0
    .long   _pe_image_size              /* size of image */
    .long   0x1000                      /* size of headers */
    .long   0                           /* checksum */
    .word   10                          /* subsystem: EFI application */
    .word   0
    .quad   0, 0, 0, 0                  /* stack and heap sizes */
    .long   0
    .long   6                           /* data directories */
    .quad   0, 0, 0, 0, 0               /* export, import, resource, exception, certificate */
    .long   0x1000, 12                  /* base relocations */
pe_sections:
    .ascii  ".reloc\0\0"
    .long   12, 0x1000, 0x1000, 0x1000  /* virtual size, RVA, size in file, offset in file */
    .long   0, 0
    .word   0, 0
    .long   0x42000040                  /* initialised data, discardable, readable */
    .ascii  ".text\0\0\0"
    .long   _pe_image_size - 0x2000, 0x2000, _pe_file_size - 0x2000, 0x2000
    .long   0, 0
    .word   0, 0
    .long   0xE0000020                  /* code, executable, readable, writable */
    .org    _start + 0x1000
    .long   0, 12                       /* one relocation block for page 0 ... */
    .word   0, 0                        /* ... holding two "do nothing" entries */
    .org    _start + 0x2000

/* UEFI entry (Microsoft calling convention: rcx = image handle, rdx = system table), on the firmware's stack
 * and page tables. efi_main() (efi.c) only returns when it could not start the kernel. */
    .code64
    .global efi_entry
efi_entry:
    pushq   %rdi                        /* the caller's in the Microsoft ABI, ours to use in the System V one */
    pushq   %rsi
    subq    $8, %rsp
    movq    %rcx, %rdi
    movq    %rdx, %rsi
    leaq    _start(%rip), %rdx          /* where the image was loaded */
    call    efi_main
    addq    $8, %rsp
    popq    %rsi
    popq    %rdi
    ret

    .code32
boot32:                                 /* eax = Multiboot magic, ebx = Multiboot information */
    cli
    cld
    movl    %eax, %ebp
    movl    %ebx, %esi
    movl    $PA(_bss_start), %edi       /* clear .bss (page tables and stacks live there) */
    movl    $PA(_bss_end), %ecx
    subl    %edi, %ecx
    shrl    $2, %ecx
    xorl    %eax, %eax
    rep stosl
    movl    $PA(_boot_stack_top), %esp

    movl    $0x80000001, %eax           /* long mode and no-execute are required */
    cpuid
    andl    $((1 << 29) | (1 << 20)), %edx
    cmpl    $((1 << 29) | (1 << 20)), %edx
    jne     no_long_mode

    /* A throw-away identity map of the first GB with 2 MB pages: just enough to enter long mode and reach
     * start64, which builds the real tables */
    movl    $(PA(mb_pdpt) + 3), PA(mb_pml4)
    movl    $(PA(mb_pd) + 3), PA(mb_pdpt)
    movl    $PA(mb_pd), %edi
    xorl    %ecx, %ecx
2:  movl    %ecx, %eax
    shll    $21, %eax
    orl     $0x83, %eax                 /* present, writable, 2 MB page */
    movl    %eax, (%edi, %ecx, 8)
    incl    %ecx
    cmpl    $512, %ecx
    jb      2b

    movl    %cr4, %eax
    orl     $(1 << 5), %eax             /* PAE */
    movl    %eax, %cr4
    movl    $PA(mb_pml4), %eax
    movl    %eax, %cr3
    movl    $0xC0000080, %ecx           /* EFER: long mode enable */
    rdmsr
    orl     $(1 << 8), %eax
    wrmsr
    movl    %cr0, %eax
    orl     $(1 << 31), %eax            /* paging */
    movl    %eax, %cr0
    lgdt    PA(mb_gdt_ptr)
    ljmp    $0x08, $PA(mb_start64)

no_long_mode:                           /* tell the serial port and stop */
    movl    $PA(no64_msg), %esi
3:  lodsb
    testb   %al, %al
    jz      4f
    movw    $0x3f8, %dx
    outb    %al, %dx
    jmp     3b
4:  hlt
    jmp     4b
no64_msg:
    .asciz  "MeoOS: this CPU has no 64-bit mode with no-execute support\r\n"
    .balign 4
mb_gdt_ptr:
    .word   3 * 8 - 1
    .long   PA(gdt)

    .code64
mb_start64:
    movl    %esi, %edi                  /* Multiboot information (zero-extended) */
    movl    %ebp, %esi                  /* Multiboot magic */
    /* fall through */

/* The 64-bit entry, common to every loader. In: long mode, interrupts off, the image (with .bss cleared) and
 * the loader's data identity mapped by whoever runs us, rdi = physical address of the loader's data, rsi =
 * what it is (BOOT_INFO_MAGIC or the Multiboot magic). The image may be at any 2 MB aligned address below
 * 4 GB, so up to the jump to 1: this code and early.c use only rip-relative addresses. */
    .global start64
start64:
    cli
    cld
    leaq    _boot_stack_top(%rip), %rsp
    movq    %rdi, %r12
    movq    %rsi, %r13
    movl    $0xC0000080, %ecx           /* EFER: no-execute enable (the tables use the bit) */
    rdmsr
    orl     $(1 << 11), %eax
    wrmsr
    movq    %cr0, %rax
    orq     $(1 << 16), %rax            /* WP: ring 0 honours read-only pages */
    movq    %rax, %cr0
    leaq    _start(%rip), %rdi          /* where the image is in physical memory */
    call    early_paging                /* early.c: kernel map, direct map, and identity map for this hop */
    movq    %rax, %cr3
    movabsq $1f, %rax
    jmp     *%rax
1:  movq    $_boot_stack_top, %rsp      /* from here on the kernel runs at its link address */
    lgdt    gdt_ptr
    movl    $0x10, %eax
    movl    %eax, %ds
    movl    %eax, %es
    movl    %eax, %ss
    movl    %eax, %fs
    movl    %eax, %gs
    pushq   $0x08
    pushq   $2f
    lretq
2:  movq    %r12, %rdi
    movq    %r13, %rsi
    call    x86_init                    /* arch.c: memory map, TSS, IDT, final page tables */
    call    kmain
5:  hlt
    jmp     5b

/* ---- starting another core (soc/qemu-pc/smp.c) ----
 * The code from ap_trampoline to ap_trampoline_end is copied to a page below 1 MB; a SIPI enters it in real
 * mode with CS:0 at its start. It finds its own address, goes through protected mode to long mode on tables
 * that map this page at its address and the kernel where it always is, and jumps into the kernel. At AP_P in
 * the page are the values of struct ap_params. It runs the page and writes only its own two pointers, before
 * paging is on. */
#define AP_P    0xf00
/* How far the core has got, one byte in the page (smp.c prints it for a core that does not arrive): the only
 * thing that can say anything before the core can print */
#define AP_STAGE 0xff8
#define AP(sym) ((sym) - ap_trampoline)

    .section .rodata.ap_trampoline, "a"
    .balign 16
    .global ap_trampoline, ap_trampoline_end
ap_trampoline:
    .code16
    cli
    cld
    movw    %cs, %ax
    movw    %ax, %ds
    xorl    %ebx, %ebx
    movw    %ax, %bx
    shll    $4, %ebx                        /* the page's address: kept in ebx to the end */
    movb    $1, AP_STAGE                    /* real mode */
    addl    %ebx, AP(ap_gdtr) + 2
    addl    %ebx, AP(ap_far32)
    addl    %ebx, AP(ap_far64)
    lgdtl   AP(ap_gdtr)
    movl    %cr0, %eax
    orl     $1, %eax                        /* protected mode */
    movl    %eax, %cr0
    ljmpl   *AP(ap_far32)

    .code32
ap32:
    movw    $0x10, %ax
    movw    %ax, %ds
    movw    %ax, %es
    movw    %ax, %ss
    movb    $2, AP_STAGE(%ebx)              /* protected mode */
    movl    AP_P + 4(%ebx), %eax            /* CR4 */
    movl    %eax, %cr4
    movl    AP_P + 0(%ebx), %eax            /* the start tables */
    movl    %eax, %cr3
    movl    $0xC0000080, %ecx               /* EFER */
    movl    AP_P + 8(%ebx), %eax
    movl    AP_P + 12(%ebx), %edx
    wrmsr
    movl    AP_P + 16(%ebx), %eax           /* CR0: paging on */
    movl    %eax, %cr0
    ljmpl   *AP(ap_far64)(%ebx)

    .code64
ap64:
    movl    %ebx, %ebx                      /* from here the page is written through the direct map (ap_start64) */
    movq    AP_P + 24(%rbx), %rax           /* the kernel's tables */
    movq    AP_P + 32(%rbx), %rsp
    movq    AP_P + 48(%rbx), %rdi           /* which core */
    movq    AP_P + 40(%rbx), %rcx           /* ap_start64 */
    jmp     *%rcx

    .balign 8
ap_gdt:                                     /* marked accessed already: the processor cannot write this page */
    .quad   0
    .quad   0x00CF9B000000FFFF              /* 0x08 code, 32-bit */
    .quad   0x00CF93000000FFFF              /* 0x10 data */
    .quad   0x00AF9B000000FFFF              /* 0x18 code, 64-bit */
ap_gdtr:
    .word   4 * 8 - 1
    .long   AP(ap_gdt)
ap_far32:
    .long   AP(ap32)
    .word   0x08
ap_far64:
    .long   AP(ap64)
    .word   0x18
ap_trampoline_end:

    .section .text, "ax"
    .global ap_start64
ap_start64:
    movq    %rax, %cr3
    movabsq $DMAP_BASE + AP_STAGE, %rax
    movb    $3, (%rax, %rbx)                /* long mode, on the kernel's tables */
    xorl    %ebp, %ebp
    andq    $~15, %rsp
    call    x86_ap_main

    .macro pop_registers
    popq    %rdi
    popq    %rsi
    popq    %rdx
    popq    %r10
    popq    %r8
    popq    %r9
    popq    %rax
    popq    %rbx
    popq    %rcx
    popq    %rbp
    popq    %r11
    popq    %r12
    popq    %r13
    popq    %r14
    popq    %r15
    .endm

/* Trap stubs: one per vector. Each leaves the same frame (arch.h): the error code (0 when the CPU pushes
 * none) and the vector, then trap_common saves the registers. x86_init() puts the addresses from trap_stubs
 * into the IDT. */
    .section .text.trap, "ax"
    .macro stub n
    .balign 16
trap_stub_\n:
    .if !((\n == 8) || ((\n >= 10) && (\n <= 14)) || (\n == 17) || (\n == 21) || (\n == 29) || (\n == 30))
    pushq   $0
    .endif
    pushq   $\n
    jmp     trap_common
    .pushsection .rodata.trap_stubs, "a"
    .quad   trap_stub_\n
    .popsection
    .endm

    .pushsection .rodata.trap_stubs, "a"
    .balign 8
    .global trap_stubs
trap_stubs:                             /* vectors 0-79, then the yield vector, then "anything else" */
    .popsection
    .altmacro
    .set    i, 0
    .rept   80
    stub    %i
    .set    i, i + 1
    .endr
    stub    128
    stub    255

/* The frame of arch.h. A trap from ring 3 arrives on the kernel stack of the running thread (TSS.rsp0) with
 * the program's GS base: swapgs brings the kernel's (arch.h, struct x86_cpu). */
    .balign 16
    .type trap_common, @function
trap_common:
    testb   $3, 24(%rsp)                /* CS of the interrupted code: ring 3? */
    jz      1f
    swapgs
1:  pushq   %r15
    pushq   %r14
    pushq   %r13
    pushq   %r12
    pushq   %r11
    pushq   %rbp
    pushq   %rcx
    pushq   %rbx
    pushq   %rax
    pushq   %r9
    pushq   %r8
    pushq   %r10
    pushq   %rdx
    pushq   %rsi
    pushq   %rdi
    cld
    cmpb    $0, x86_smap(%rip)          /* a program may have set AC, which would switch SMAP off */
    je      1f
    clac
1:  movq    8 * 15(%rsp), %rdi          /* vector */
    /* NMI, double fault and machine check may interrupt the kernel where it still has the program's GS base
     * (the first and last instructions of an entry): the saved CS does not tell, the register does. */
    cmpq    $2, %rdi
    je      5f
    cmpq    $8, %rdi
    je      5f
    cmpq    $18, %rdi
    je      5f
    testb   $3, 8 * 18(%rsp)
    jz      2f
    cmpq    $32, %rdi                   /* an exception of a program runs on its thread's stack, as a system call */
    jae     2f
    movq    %rsp, %rdi
    call    x86_user_trap               /* returns with interrupts off */
    jmp     x86_trap_exit
    /* These three: decided by the GS base itself, and what was found is put back on the way out. rbx and r15
     * (saved above, kept by C) remember it: swapped or not, and the frame that was interrupted.
     * This is correct only because all three are fatal today: like any trap it writes current_task->sp and moves
     * to the core's trap stack, so an NMI that returned to a trap entry it had interrupted would leave that
     * entry's state overwritten. A later use of NMI (a watchdog, profiling, stopping cores) must stay on its own
     * IST stack and touch neither. The three share IST 1. */
5:  xorl    %ebx, %ebx
    movl    $0xC0000101, %ecx           /* GS base: the kernel's is in the upper half */
    rdmsr
    testl   %edx, %edx
    js      7f
    swapgs
    movl    $1, %ebx
7:  movq    %rsp, %r15
    movq    8 * 15(%rsp), %rdi
    movq    %rsp, %rsi
    movq    %gs:0, %rax
    testq   %rax, %rax
    jz      8f
    movq    %rsp, (%rax)
    movq    %gs:24, %rsp
8:  call    trap_handler
    movq    %gs:0, %rax
    testq   %rax, %rax
    jz      9f
    movq    (%rax), %rsp
    cmpq    %r15, %rsp                  /* another task's frame: its CS says what it needs */
    jne     x86_trap_exit
    jmp     10f
9:  movq    %r15, %rsp
10: testl   %ebx, %ebx
    jz      x86_trap_exit
    testb   $3, 8 * 18(%rsp)
    jnz     x86_trap_exit               /* ring 3: x86_trap_exit swaps back */
    pop_registers                       /* the kernel, with the program's GS base: give it back */
    swapgs
    addq    $16, %rsp
    iretq
2:  movq    8 * 15(%rsp), %rdi
    movq    %rsp, %rsi                  /* frame */
    movq    %gs:0, %rax                 /* the running task */
    testq   %rax, %rax                  /* a trap before the scheduler exists: stay on this stack */
    jz      3f
    movq    %rsp, (%rax)                /* current_task->sp = rsp */
    movq    %gs:24, %rsp                /* the kernel handles traps on the core's own stack */
3:  call    trap_handler                /* may change current_task */
    movq    %gs:0, %rax
    testq   %rax, %rax
    jz      x86_trap_exit
    movq    (%rax), %rsp                /* rsp = current_task->sp (possibly another task) */

/* Load the frame at rsp and go where it says. Interrupts off. */
    .global x86_trap_exit
x86_trap_exit:
    testb   $3, 8 * 18(%rsp)
    jz      4f
    movq    8 * 17(%rsp), %rax          /* never iretq to an address outside the lower half: the fault would */
    shrq    $47, %rax                   /* happen in ring 0, with the program's GS base */
    jz      4f
    movq    $0, 8 * 17(%rsp)
4:  pop_registers
    testb   $3, 24(%rsp)
    jz      6f
    swapgs
6:  addq    $16, %rsp                   /* vector, error code */
    iretq

/* The GDT is written by the CPU (accessed bits, TSS busy bit), so it lives in .data */
    .data
    .balign 16
    .global gdt
gdt:
    .quad   0
    .quad   0x00AF9A000000FFFF          /* 0x08 kernel code, 64-bit */
    .quad   0x00CF92000000FFFF          /* 0x10 kernel data */
    .quad   0x00CFF2000000FFFF          /* 0x18 user data */
    .quad   0x00AFFA000000FFFF          /* 0x20 user code, 64-bit */
    .quad   0, 0                        /* 0x28 TSS (filled in by x86_init) */
gdt_ptr:
    .word   . - gdt - 1
    .quad   gdt

    .bss
    .balign 4096
    /* The kernel's page tables as early_paging() builds them and mmu.c refines them: the root, the first
     * 4 GB of the direct map in 2 MB pages, and 1 GB for the image */
    .global boot_pml4, boot_pdpt_low, boot_pd_low, boot_pdpt_kernel, boot_pd_kernel
boot_pml4:
    .space  4096
boot_pdpt_low:
    .space  4096
boot_pd_low:
    .space  4 * 4096
boot_pdpt_kernel:
    .space  4096
boot_pd_kernel:
    .space  4096
mb_pml4:                                /* Multiboot entry only, see boot32 */
    .space  4096
mb_pdpt:
    .space  4096
mb_pd:
    .space  4096
    .global _boot_stack, _boot_stack_top, _irq_stack_top, _fault_stack_top
_boot_stack:                            /* becomes the stack of task 0 (idle) */
    .space  16384
_boot_stack_top:
    .space  16384
_irq_stack_top:
    .space  8192
_fault_stack_top:
