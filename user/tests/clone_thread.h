/* A thread made with the system call alone, for the test programs that try clone() and its flags themselves
 * (programs make threads with user/lib/thread.c). */
#pragma once
#include "testarch.h"   /* user/tests/arch/<arch>/ */

#define SYS_clone_nr  220
/* CLONE_VM, FS, FILES, SIGHAND, THREAD, SYSVSEM, PARENT_SETTID, CHILD_CLEARTID */
#define THREAD_FLAGS  (0x100 | 0x200 | 0x400 | 0x800 | 0x10000 | 0x40000 | 0x100000 | 0x200000)

/* clone(); in the new thread call fn(arg), then exit(). Returns the thread id or -errno. */
static long clone_call(long flags, void (*fn)(void *), void *arg, void *stack_top, volatile int *ptid, volatile int *ctid)
{
    return test_clone(flags, stack_top, ptid, ctid, (void *)fn, arg);
}
