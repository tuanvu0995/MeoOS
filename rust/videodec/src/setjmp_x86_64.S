/* setjmp and longjmp for libvpx on x86-64 (System V), as src/setjmp.S is for ARM64: the registers a called
 * function must keep, the caller's stack pointer and the return address. */
    .text
    .global vd_setjmp
    .type vd_setjmp, @function
vd_setjmp:
    movq %rbx, 0(%rdi)
    movq %rbp, 8(%rdi)
    movq %r12, 16(%rdi)
    movq %r13, 24(%rdi)
    movq %r14, 32(%rdi)
    movq %r15, 40(%rdi)
    leaq 8(%rsp), %rax          /* the stack as it is after the return */
    movq %rax, 48(%rdi)
    movq (%rsp), %rax
    movq %rax, 56(%rdi)
    xorl %eax, %eax
    ret

    .global vd_longjmp
    .type vd_longjmp, @function
vd_longjmp:
    movl %esi, %eax             /* setjmp returns the value, never 0 */
    testl %eax, %eax
    jnz 1f
    incl %eax
1:  movq 0(%rdi), %rbx
    movq 8(%rdi), %rbp
    movq 16(%rdi), %r12
    movq 24(%rdi), %r13
    movq 32(%rdi), %r14
    movq 40(%rdi), %r15
    movq 48(%rdi), %rsp
    jmpq *56(%rdi)
    .section .note.GNU-stack, "", @progbits
