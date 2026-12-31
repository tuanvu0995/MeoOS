/* Hold a known value in every register and in the flags, and look at them until *stop: 0 if all stayed, else
 * the number of the first that did not (31: the flags, 32: a vector register). Leaf code, written so that no
 * register is left to the compiler: rdi holds `stop`, rax is for comparing. */
#pragma once
long spin_check(volatile int *stop);
__asm__(".pushsection .text\n"
        ".global spin_check\n"
        "spin_check:\n"
        "  pushq %rbx\n  pushq %rbp\n  pushq %r12\n  pushq %r13\n  pushq %r14\n  pushq %r15\n"
        "  movq $1, %rbx\n  movq $2, %rcx\n  movq $3, %rdx\n  movq $4, %rsi\n  movq $5, %rbp\n"
        "  .irp n,8,9,10,11,12,13,14,15\n"
        "  movq $(\\n * 257), %r\\n\n"
        "  .endr\n"
        "  .irp n,0,7,8,15\n"
        "  movq $(\\n + 1), %rax\n  movq %rax, %xmm\\n\n"
        "  .endr\n"
        "1:\n"
        "  movl $1, %eax\n  cmpq $1, %rbx\n  jne 3f\n"
        "  movl $2, %eax\n  cmpq $2, %rcx\n  jne 3f\n"
        "  movl $3, %eax\n  cmpq $3, %rdx\n  jne 3f\n"
        "  movl $4, %eax\n  cmpq $4, %rsi\n  jne 3f\n"
        "  movl $5, %eax\n  cmpq $5, %rbp\n  jne 3f\n"
        "  .irp n,8,9,10,11,12,13,14,15\n"
        "  movl $\\n, %eax\n  cmpq $(\\n * 257), %r\\n\n  jne 3f\n"
        "  .endr\n"
        /* carry, parity, adjust, zero, sign, direction and overflow, all set and all as they were */
        "  pushq $0xcd7\n  popfq\n  nop\n  nop\n  nop\n  nop\n  pushfq\n  popq %rax\n  cld\n"
        "  andl $0xcd5, %eax\n  cmpl $0xcd5, %eax\n  movl $31, %eax\n  jne 3f\n"
        "  .irp n,0,7,8,15\n"
        "  movq %xmm\\n, %rax\n  cmpq $(\\n + 1), %rax\n  movl $32, %eax\n  jne 3f\n"
        "  .endr\n"
        "  cmpl $0, (%rdi)\n  je 1b\n"
        "  xorl %eax, %eax\n"
        "3:\n"
        "  popq %r15\n  popq %r14\n  popq %r13\n  popq %r12\n  popq %rbp\n  popq %rbx\n"
        "  ret\n"
        ".popsection\n");
