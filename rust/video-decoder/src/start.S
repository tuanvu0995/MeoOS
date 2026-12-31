/* The entry of the decoder: what crt1.o of glibc does, so that the build needs no file of it. main() is called by
 * __libc_start_main of the loaded libc (GLIBC_2.34). */
    .text
    .globl _start
    .type _start, @function
_start:
    xorl %ebp, %ebp
    movq %rdx, %r9              /* rtld_fini */
    popq %rsi                   /* argc */
    movq %rsp, %rdx             /* argv */
    andq $-16, %rsp
    pushq %rax
    pushq %rsp                  /* stack_end */
    xorl %r8d, %r8d             /* fini */
    xorl %ecx, %ecx             /* init */
    leaq main(%rip), %rdi
    call *__libc_start_main@GOTPCREL(%rip)
    hlt
    .size _start, . - _start
    .section .note.GNU-stack,"",@progbits
