/* MeoOS - AArch64 entry point, MMU setup, exception vectors and context switch */

#define FRAME 272

    .section .text.entry
    .global _start
    .type _start, @function
_start:
    msr     daifset, #0xf
    bl      drop_to_el1
    msr     spsel, #1
    ldr     x0, =_boot_stack_top
    mov     sp, x0
    bl      cpu_setup
    msr     tpidr_el1, xzr              /* no current task yet (arch_current_task) */

    /* clear .bss */
    ldr     x0, =_bss_start
    ldr     x1, =_bss_end
2:  cmp     x0, x1
    b.hs    3f
    str     xzr, [x0], #8
    b       2b
3:  bl      mmu_init
    bl      kmain
4:  wfi
    b       4b

/* A core started after boot (PSCI CPU_ON): x0 = its idle task. Nothing in RAM that the boot core wrote
 * is read before the MMU and the caches are on (the boot core's data may still sit in its cache);
 * the page tables are reached by the table walker, which uses the caches like the boot core does. */
    .global arch_secondary_entry
    .type arch_secondary_entry, @function
arch_secondary_entry:
    msr     daifset, #0xf
    mov     x19, x0
    bl      drop_to_el1
    msr     spsel, #1
    bl      cpu_setup
    bl      mmu_enable
    msr     tpidr_el1, x19              /* current task = the idle task of this core */
    ldr     x0, [x19]                   /* task.sp: top of its stack */
    mov     sp, x0
    bl      smp_secondary_main
4:  wfi
    b       4b

/* QEMU "virt" starts a core in EL1; with virtualization=on it is EL2: drop to EL1. Uses x0, returns to x30. */
drop_to_el1:
    mrs     x0, CurrentEL
    lsr     x0, x0, #2
    cmp     x0, #2
    b.ne    1f
    mov     x0, #(1 << 31)              /* HCR_EL2.RW: EL1 is AArch64 */
    msr     hcr_el2, x0
    mov     x0, #0x3c5                  /* EL1h, all interrupts masked */
    msr     spsr_el2, x0
    msr     elr_el2, x30
    eret
1:  ret

/* Per-core registers that do not depend on the MMU. Uses x0. */
cpu_setup:
    mov     x0, #(3 << 20)              /* CPACR_EL1.FPEN: allow FP/SIMD without trapping (libgcc, user apps) */
    msr     cpacr_el1, x0
    ldr     x0, =_vectors
    msr     vbar_el1, x0
    mov     x0, #2                      /* CNTKCTL_EL1.EL0VCTEN: user code may read the virtual counter (time without a system call) */
    msr     cntkctl_el1, x0
    ret

/* Identity map: 0-1GB = device memory (UART, GIC, virtio...), 1-2GB = RAM in 2MB blocks:
 *   block 0 (QEMU's device tree)          read/write, never executable
 *   blocks holding code and read-only data read-only, executable   (the system image: immutable while running)
 *   everything after (_rx_end)            read/write, never executable (data, heap, stacks)
 * The 0-1GB table goes into TTBR1's table (l1_high), not into the identity map: the kernel reaches devices at
 * KERNEL_HIGH_BASE plus the physical address, and processes have the low addresses.
 * 2-4GB = RAM in two 1GB blocks, read/write, never executable. How much of 1-4GB really is RAM comes
 * from the device tree later (platform_ram); nothing touches the rest. This map ends at 4GB: RAM from there up
 * is in l1_high (TTBR1, arch_map_high_ram()).
 * Without the MMU every access is device-type: unaligned accesses fault and nothing is cached. */
    .type mmu_init, @function
mmu_init:
    ldr     x0, =l1_high
    ldr     x1, =l2_io_table
    orr     x1, x1, #3                  /* table descriptor for 0-1GB, upper half */
    str     x1, [x0]
    ldr     x0, =l1_table
    /* 512 2MB device blocks: AF, AttrIndx 0 = device-nGnRnE, never executable (arch_map_io() may change some) */
    ldr     x2, =l2_io_table
    ldr     x6, =(0x401 | (3 << 53))
    mov     x5, #0
0:  orr     x8, x6, x5, lsl #21
    str     x8, [x2, x5, lsl #3]
    add     x5, x5, #1
    cmp     x5, #512
    b.lo    0b
    ldr     x1, =l2_table
    orr     x1, x1, #3                  /* table descriptor for 1GB-2GB */
    str     x1, [x0, #8]
    ldr     x1, =(0x80000000 | 0x705 | (3 << 53))   /* 2-3GB: same attributes as the read/write 2MB blocks below */
    str     x1, [x0, #16]
    ldr     x1, =(0xc0000000 | 0x705 | (3 << 53))   /* 3-4GB */
    str     x1, [x0, #24]
    /* fill the 512 2MB blocks of l2_table */
    ldr     x2, =l2_table
    ldr     x3, =_rx_end
    ldr     x4, =0x40000000
    ldr     x9, =0x40200000
    ldr     x6, =(0x705 | (3 << 53))    /* RW, no execute: AF, inner shareable, AttrIndx 1 = normal write-back */
    ldr     x7, =(0x705 | (1 << 7) | (1 << 54))    /* AP[2] = read-only, executable for the kernel, never for user code (UXN) */
    mov     x5, #0
1:  orr     x8, x4, x6
    cmp     x4, x9
    b.lo    2f
    cmp     x4, x3
    b.hs    2f
    orr     x8, x4, x7
2:  str     x8, [x2, x5, lsl #3]
    add     x4, x4, #0x200000
    add     x5, x5, #1
    cmp     x5, #512
    b.lo    1b
    /* fall through: the tables are built, turn the MMU on for this core */

/* Per core: point the MMU at the shared kernel tables and turn it and the caches on. Uses x0 to x3. */
mmu_enable:
    ldr     x0, =l1_high                /* TTBR1: RAM from 4 GB up, filled once the RAM size is known */
    msr     ttbr1_el1, x0
    ldr     x0, =l1_table
    ldr     x1, =0x44ff00               /* MAIR: attr0 = 0x00 (device-nGnRnE), attr1 = 0xff (normal write-back),
                                         * attr2 = 0x44 (normal, not cached) */
    msr     mair_el1, x1
    ldr     x1, =(25 | (1 << 8) | (1 << 10) | (3 << 12) | (25 << 16) | (1 << 24) | (1 << 26) | (3 << 28) | (2 << 30))
                                        /* T0SZ=T1SZ=25 (39-bit VA, start at level 1), walks write-back and inner
                                         * shareable for both halves, TG0=TG1=4K, ASID from TTBR0 */
    mrs     x2, id_aa64mmfr0_el1        /* IPS: the CPU's physical address size, at most 48 bits */
    and     x2, x2, #0xf
    mov     x3, #5
    cmp     x2, x3
    csel    x2, x2, x3, lo
    orr     x1, x1, x2, lsl #32
    msr     tcr_el1, x1
    msr     ttbr0_el1, x0
    dsb     sy
    isb
    tlbi    vmalle1
    dsb     sy
    isb
    mrs     x0, sctlr_el1
    orr     x0, x0, #1                  /* M */
    orr     x0, x0, #(1 << 2)           /* C */
    orr     x0, x0, #(1 << 12)          /* I */
    bic     x0, x0, #(1 << 1)           /* A: no alignment checks */
    /* WXN stays off: a process with the right to generate code has writable and executable pages. W^X is kept
     * where entries are built: every kernel mapping but the code is PXN (above, arch.c), user pages are always
     * PXN, and mmu.c makes one both writable and executable only when the system call layer asked for that. */
    bic     x0, x0, #(1 << 19)
    /* For user code, as C libraries and JIT compilers expect (__clear_cache, memset): DC ZVA (DZE), reading
     * CTR_EL0 (UCT), DC CVAU and IC IVAU (UCI) */
    orr     x0, x0, #(1 << 14)
    orr     x0, x0, #(1 << 15)
    orr     x0, x0, #(1 << 26)
    /* PAN, where the CPU has it (ARMv8.1): the kernel cannot reach memory through a user address. It never
     * means to (it looks the page up and uses its own address), so a fault here is a bug found. */
    mrs     x1, id_aa64mmfr1_el1
    ubfx    x1, x1, #20, #4
    cbz     x1, 3f
    bic     x0, x0, #(1 << 23)          /* SPAN=0: taking an exception sets PAN */
    .arch_extension pan
    msr     pan, #1
3:  msr     sctlr_el1, x0
    isb
    ret

/* Exception vectors. Kernel tasks run in EL1h ("current EL, SP_ELx"); user processes run in EL0 and
 * arrive through "lower EL, AArch64" on the kernel stack of their task (SP_EL1). */
    .section .text.vectors
    .balign 2048
    .global _vectors
_vectors:
    .macro vec type
    .balign 128
    sub     sp, sp, #FRAME
    stp     x0, x1, [sp, #0]            /* x0/x1 first: the stub needs x0 for the vector type */
    mov     w0, #\type
    b       trap_entry
    .endm
    vec 4; vec 4; vec 4; vec 4          /* current EL, SP_EL0 */
    vec 0; vec 1; vec 2; vec 3          /* current EL, SP_ELx: sync, irq, fiq, serror */
    .balign 128                         /* lower EL, AArch64: sync (system call, fault) */
    sub     sp, sp, #FRAME
    stp     x0, x1, [sp, #0]
    b       el0_sync
    vec 1; vec 4; vec 4                 /* lower EL, AArch64: irq (same path as the kernel's), fiq, serror */
    vec 4; vec 4; vec 4; vec 4          /* lower EL, AArch32 */

    .section .text.trap
    .balign 4
    .global trap_entry
    .type trap_entry, @function
trap_entry:                             /* sp already moved down by FRAME, x0/x1 saved, w0 = type */
    stp     x2, x3,   [sp, #16]
    stp     x4, x5,   [sp, #32]
    stp     x6, x7,   [sp, #48]
    stp     x8, x9,   [sp, #64]
    stp     x10, x11, [sp, #80]
    stp     x12, x13, [sp, #96]
    stp     x14, x15, [sp, #112]
    stp     x16, x17, [sp, #128]
    stp     x18, x19, [sp, #144]
    stp     x20, x21, [sp, #160]
    stp     x22, x23, [sp, #176]
    stp     x24, x25, [sp, #192]
    stp     x26, x27, [sp, #208]
    stp     x28, x29, [sp, #224]
    mrs     x2, elr_el1
    mrs     x3, spsr_el1
    mrs     x4, sp_el0
    stp     x30, x2,  [sp, #240]
    stp     x3, x4,   [sp, #256]        /* SPSR, and the user stack pointer of a process */
    mrs     x3, tpidr_el1               /* the running task; its first two fields are sp and cpu */
    mov     x1, sp                      /* a1 = frame */
    str     x1, [x3]                    /* task->sp = sp */
    ldr     x2, [x3, #8]                /* task->cpu */
    ldr     x2, [x2]                    /* cpu->irq_stack_top */
    mov     sp, x2                      /* the kernel handles traps on the core's own stack */
    bl      trap_handler                /* takes and releases the kernel lock; may change the running task */
    mrs     x1, tpidr_el1
    ldr     x2, [x1]
    mov     sp, x2                      /* sp = task->sp (possibly another task) */
    ldp     x30, x2,  [sp, #240]
    ldp     x3, x4,   [sp, #256]
    msr     elr_el1, x2
    msr     spsr_el1, x3
    msr     sp_el0, x4
    ldp     x0, x1,   [sp, #0]
    ldp     x2, x3,   [sp, #16]
    ldp     x4, x5,   [sp, #32]
    ldp     x6, x7,   [sp, #48]
    ldp     x8, x9,   [sp, #64]
    ldp     x10, x11, [sp, #80]
    ldp     x12, x13, [sp, #96]
    ldp     x14, x15, [sp, #112]
    ldp     x16, x17, [sp, #128]
    ldp     x18, x19, [sp, #144]
    ldp     x20, x21, [sp, #160]
    ldp     x22, x23, [sp, #176]
    ldp     x24, x25, [sp, #192]
    ldp     x26, x27, [sp, #208]
    ldp     x28, x29, [sp, #224]
    add     sp, sp, #FRAME
    eret

/* A user process trapped: a system call (svc), a page fault or an illegal operation. Unlike interrupts this
 * is handled on the task's own kernel stack with interrupts on, so the handler may sleep and be preempted
 * like any kernel task, and be resumed by another core. The frame has the layout of trap_entry's (arch.h).
 * The kernel lock (include/smp.h) is not taken here: the two stretches with interrupts masked, before
 * daifclr and after daifset, touch only this task's stack and registers. */
    .balign 4
    .type el0_sync, @function
el0_sync:                               /* sp already moved down by FRAME, x0/x1 saved */
    stp     x2, x3,   [sp, #16]
    stp     x4, x5,   [sp, #32]
    stp     x6, x7,   [sp, #48]
    stp     x8, x9,   [sp, #64]
    stp     x10, x11, [sp, #80]
    stp     x12, x13, [sp, #96]
    stp     x14, x15, [sp, #112]
    stp     x16, x17, [sp, #128]
    stp     x18, x19, [sp, #144]
    stp     x20, x21, [sp, #160]
    stp     x22, x23, [sp, #176]
    stp     x24, x25, [sp, #192]
    stp     x26, x27, [sp, #208]
    stp     x28, x29, [sp, #224]
    mrs     x2, elr_el1
    mrs     x3, spsr_el1
    mrs     x4, sp_el0
    stp     x30, x2,  [sp, #240]
    stp     x3, x4,   [sp, #256]
    mov     x0, sp                      /* frame */
    mrs     x1, esr_el1                 /* read before interrupts are on: a nested exception overwrites them */
    mrs     x2, far_el1
    mov     x29, #0
    msr     daifclr, #2
    bl      el0_sync_handler
    msr     daifset, #2
    ldp     x30, x2,  [sp, #240]
    ldp     x3, x4,   [sp, #256]
    msr     elr_el1, x2
    msr     spsr_el1, x3
    msr     sp_el0, x4
    ldp     x0, x1,   [sp, #0]
    ldp     x2, x3,   [sp, #16]
    ldp     x4, x5,   [sp, #32]
    ldp     x6, x7,   [sp, #48]
    ldp     x8, x9,   [sp, #64]
    ldp     x10, x11, [sp, #80]
    ldp     x12, x13, [sp, #96]
    ldp     x14, x15, [sp, #112]
    ldp     x16, x17, [sp, #128]
    ldp     x18, x19, [sp, #144]
    ldp     x20, x21, [sp, #160]
    ldp     x22, x23, [sp, #176]
    ldp     x24, x25, [sp, #192]
    ldp     x26, x27, [sp, #208]
    ldp     x28, x29, [sp, #224]
    add     sp, sp, #FRAME
    eret

/* long user_run(uint64_t entry, uint64_t user_sp, uint64_t ctx[13])
 * Enter user mode for the first time. The kernel context of the caller is kept in ctx; the call returns
 * when the process ends: user_return(ctx, code) makes it return code. From here on the rest of this kernel
 * stack belongs to the process's system calls. No kernel value is left in a register. */
    .global user_run
    .type user_run, @function
user_run:
    stp     x19, x20, [x2, #0]
    stp     x21, x22, [x2, #16]
    stp     x23, x24, [x2, #32]
    stp     x25, x26, [x2, #48]
    stp     x27, x28, [x2, #64]
    stp     x29, x30, [x2, #80]
    mov     x3, sp
    str     x3,       [x2, #96]
    msr     daifset, #2
    msr     elr_el1, x0
    msr     sp_el0, x1
    msr     spsr_el1, xzr               /* EL0t, interrupts on */
    mov     x0, #0;  mov x1, #0;  mov x2, #0;  mov x3, #0;  mov x4, #0;  mov x5, #0;  mov x6, #0;  mov x7, #0
    mov     x8, #0;  mov x9, #0;  mov x10, #0; mov x11, #0; mov x12, #0; mov x13, #0; mov x14, #0; mov x15, #0
    mov     x16, #0; mov x17, #0; mov x18, #0; mov x19, #0; mov x20, #0; mov x21, #0; mov x22, #0; mov x23, #0
    mov     x24, #0; mov x25, #0; mov x26, #0; mov x27, #0; mov x28, #0; mov x29, #0; mov x30, #0
    eret

/* long user_run_frame(const uint64_t frame[34], uint64_t ctx[13])
 * user_run() for a process that does not start with cleared registers (the child of vfork()): the context is
 * kept the same way, then arch_user_start() loads the frame. */
    .global user_run_frame
    .type user_run_frame, @function
user_run_frame:
    stp     x19, x20, [x1, #0]
    stp     x21, x22, [x1, #16]
    stp     x23, x24, [x1, #32]
    stp     x25, x26, [x1, #48]
    stp     x27, x28, [x1, #64]
    stp     x29, x30, [x1, #80]
    mov     x3, sp
    str     x3,       [x1, #96]
    b       arch_user_start

/* void arch_user_start(const uint64_t frame[34]): to user mode with the registers of the frame (the layout
 * of a trap frame, arch.h). A new thread starts this way; the kernel stack below the frame is its from here. */
    .global arch_user_start
    .type arch_user_start, @function
arch_user_start:
    msr     daifset, #2
    ldp     x30, x2,  [x0, #240]
    ldp     x3, x4,   [x0, #256]
    msr     elr_el1, x2
    msr     spsr_el1, x3
    msr     sp_el0, x4
    ldp     x2, x3,   [x0, #16]
    ldp     x4, x5,   [x0, #32]
    ldp     x6, x7,   [x0, #48]
    ldp     x8, x9,   [x0, #64]
    ldp     x10, x11, [x0, #80]
    ldp     x12, x13, [x0, #96]
    ldp     x14, x15, [x0, #112]
    ldp     x16, x17, [x0, #128]
    ldp     x18, x19, [x0, #144]
    ldp     x20, x21, [x0, #160]
    ldp     x22, x23, [x0, #176]
    ldp     x24, x25, [x0, #192]
    ldp     x26, x27, [x0, #208]
    ldp     x28, x29, [x0, #224]
    ldp     x0, x1,   [x0, #0]
    eret

/* void user_return(uint64_t ctx[13], long code): called in a system call or fault handler of the process */
    .global user_return
    .type user_return, @function
user_return:
    ldp     x19, x20, [x0, #0]
    ldp     x21, x22, [x0, #16]
    ldp     x23, x24, [x0, #32]
    ldp     x25, x26, [x0, #48]
    ldp     x27, x28, [x0, #64]
    ldp     x29, x30, [x0, #80]
    ldr     x3,       [x0, #96]
    mov     sp, x3                      /* interrupts are on: proc_exit() is never called with them masked */
    mov     x0, x1
    ret

/* FP/SIMD state of a process: 32 registers of 128 bits, FPSR, FPCR (528 bytes). The kernel itself never
 * uses these registers, so they are saved only for processes that do (see trap.c). */
    .arch_extension fp
    .arch_extension simd
    .global fp_save
    .type fp_save, @function
fp_save:
    stp     q0, q1,   [x0, #0]
    stp     q2, q3,   [x0, #32]
    stp     q4, q5,   [x0, #64]
    stp     q6, q7,   [x0, #96]
    stp     q8, q9,   [x0, #128]
    stp     q10, q11, [x0, #160]
    stp     q12, q13, [x0, #192]
    stp     q14, q15, [x0, #224]
    stp     q16, q17, [x0, #256]
    stp     q18, q19, [x0, #288]
    stp     q20, q21, [x0, #320]
    stp     q22, q23, [x0, #352]
    stp     q24, q25, [x0, #384]
    stp     q26, q27, [x0, #416]
    stp     q28, q29, [x0, #448]
    stp     q30, q31, [x0, #480]
    mrs     x1, fpsr
    mrs     x2, fpcr
    str     x1,       [x0, #512]
    str     x2,       [x0, #520]
    ret
    .global fp_restore
    .type fp_restore, @function
fp_restore:
    ldp     q0, q1,   [x0, #0]
    ldp     q2, q3,   [x0, #32]
    ldp     q4, q5,   [x0, #64]
    ldp     q6, q7,   [x0, #96]
    ldp     q8, q9,   [x0, #128]
    ldp     q10, q11, [x0, #160]
    ldp     q12, q13, [x0, #192]
    ldp     q14, q15, [x0, #224]
    ldp     q16, q17, [x0, #256]
    ldp     q18, q19, [x0, #288]
    ldp     q20, q21, [x0, #320]
    ldp     q22, q23, [x0, #352]
    ldp     q24, q25, [x0, #384]
    ldp     q26, q27, [x0, #416]
    ldp     q28, q29, [x0, #448]
    ldp     q30, q31, [x0, #480]
    ldr     x1,       [x0, #512]
    ldr     x2,       [x0, #520]
    msr     fpsr, x1
    msr     fpcr, x2
    ret

    .section .bss
    .balign 4096
    .global l1_table
l1_table:
    .space 4096
    .balign 4096
    .global l1_high
l1_high:
    .space 4096
    .global l2_table
l2_table:
    .space 4096
    .global l2_io_table
l2_io_table:
    .space 4096
    .balign 16
    .global _boot_stack
_boot_stack:
    .space 8192
    .global _boot_stack_top
_boot_stack_top:
    .space 8192
    .global _irq_stack_top
_irq_stack_top:
