/* MeoOS stage loader entry: stack, .bss, then C. The MMU and the caches stay off. */
    .section .text.entry
    .global _start
_start:
    msr     daifset, #0xf
    ldr     x0, =_stack_top
    mov     sp, x0
    ldr     x0, =_bss_start
    ldr     x1, =_bss_end
1:  cmp     x0, x1
    b.hs    2f
    str     xzr, [x0], #8
    b       1b
2:  bl      loader_main
3:  wfi
    b       3b

/* void boot_jump(uint64_t entry): start the loaded system image */
    .global boot_jump
boot_jump:
    ic      iallu
    dsb     sy
    isb
    br      x0
