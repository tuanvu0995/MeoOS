/* Written in src/setjmp.S (ARM64) and src/setjmp_x86_64.S, under names of our own so that a C library may have the real ones. */
#pragma once
typedef long jmp_buf[22];
int vd_setjmp(jmp_buf env) __attribute__((returns_twice));
void vd_longjmp(jmp_buf env, int value) __attribute__((noreturn));
#define setjmp vd_setjmp
#define longjmp vd_longjmp
