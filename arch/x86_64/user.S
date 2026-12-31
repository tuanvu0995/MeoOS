/* The ways between the kernel and ring 3 that are not traps (those: start.S): the syscall instruction, the
 * first entry into a program and the way out of it. The frame is the one of arch.h; the offsets of struct
 * x86_cpu are the ones there. */

#define CPU_KSTACK  8
#define CPU_URSP    16
#define USER_SS     0x1b                /* SEG_UDATA, ring 3 */
#define USER_CS     0x23                /* SEG_UCODE, ring 3 */

/* LSTAR. In: rcx = return address, r11 = rflags, interrupts off (SFMASK), still the program's stack and GS. */
    .section .text
    .balign 16
    .global x86_syscall_entry
    .type x86_syscall_entry, @function
x86_syscall_entry:
    swapgs
    movq    %rsp, %gs:CPU_URSP
    movq    %gs:CPU_KSTACK, %rsp
    pushq   $USER_SS
    pushq   %gs:CPU_URSP
    pushq   %r11
    pushq   $USER_CS
    pushq   %rcx
    pushq   $0                          /* error code */
    pushq   $256                        /* vector: none */
    pushq   %r15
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
    movq    %rsp, %rdi
    sti
    call    x86_syscall
    cli
    /* sysret gives back rip and rflags only through rcx and r11: a frame where they differ (a signal's return,
     * execve, a restart) goes back with iretq. So does an address sysret would fault on in ring 0. */
    movq    8 * 8(%rsp), %rax           /* rcx */
    cmpq    8 * 17(%rsp), %rax          /* rip */
    jne     x86_trap_exit
    movq    8 * 10(%rsp), %rax          /* r11 */
    cmpq    8 * 19(%rsp), %rax          /* rflags */
    jne     x86_trap_exit
    movq    8 * 17(%rsp), %rax
    shrq    $47, %rax
    jnz     x86_trap_exit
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
    movq    40(%rsp), %rsp              /* past vector, error code, rip, cs, rflags: the program's rsp */
    swapgs
    sysretq

    .macro save_context to
    movq    %rbx, 0(\to)
    movq    %rbp, 8(\to)
    movq    %r12, 16(\to)
    movq    %r13, 24(\to)
    movq    %r14, 32(\to)
    movq    %r15, 40(\to)
    movq    %rsp, 48(\to)
    .endm

/* long user_run(uint64_t entry, uint64_t user_sp, uint64_t kctx[13])
 * Enter ring 3 for the first time. The kernel context of the caller is kept in kctx; the call returns when the
 * process ends: user_return(kctx, code) makes it return code. From here on the kernel stack below belongs to
 * the thread's traps. No kernel value is left in a register. */
    .global user_run
    .type user_run, @function
user_run:
    save_context %rdx
    andq    $-16, %rsp
    movq    %rdi, %r12
    movq    %rsi, %r13
    cli
    movq    %rsp, %rdi
    call    x86_set_kstack
    pushq   $USER_SS
    pushq   %r13
    pushq   $0x202                      /* interrupts on */
    pushq   $USER_CS
    pushq   %r12
    xorl    %eax, %eax
    xorl    %ebx, %ebx
    xorl    %ecx, %ecx
    xorl    %edx, %edx
    xorl    %esi, %esi
    xorl    %edi, %edi
    xorl    %ebp, %ebp
    xorl    %r8d, %r8d
    xorl    %r9d, %r9d
    xorl    %r10d, %r10d
    xorl    %r11d, %r11d
    xorl    %r12d, %r12d
    xorl    %r13d, %r13d
    xorl    %r14d, %r14d
    xorl    %r15d, %r15d
    swapgs
    iretq

/* long user_run_frame(const uint64_t *frame, uint64_t kctx[13]): user_run() for a process that starts with the
 * registers of a frame (the child of vfork()) */
    .global user_run_frame
    .type user_run_frame, @function
user_run_frame:
    save_context %rsi
    andq    $-16, %rsp
    movq    %rdi, %r12
    cli
    movq    %rsp, %rdi
    call    x86_set_kstack
    movq    %r12, %rdi
    /* fall through */

/* void x86_enter_frame(const uint64_t *frame): load these registers, wherever the frame lies */
    .global x86_enter_frame
    .type x86_enter_frame, @function
x86_enter_frame:
    cli
    movq    %rdi, %rsp
    jmp     x86_trap_exit

/* void user_return(uint64_t kctx[13], long code): called in a system call or fault handler of the process */
    .global user_return
    .type user_return, @function
user_return:
    movq    0(%rdi), %rbx
    movq    8(%rdi), %rbp
    movq    16(%rdi), %r12
    movq    24(%rdi), %r13
    movq    32(%rdi), %r14
    movq    40(%rdi), %r15
    movq    48(%rdi), %rsp              /* interrupts are on: proc_exit() is never called with them masked */
    movq    %rsi, %rax
    ret
