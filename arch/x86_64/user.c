/* User processes on x86-64 (include/proc.h, docs/arch-porting.md): the CPU's set-up for ring 3, what goes with
 * a thread across task switches (address space, kernel stack, FS base, FPU/SSE/AVX state), system calls and the
 * faults of programs. System calls and faults run on the thread's own kernel stack with interrupts on and
 * without the kernel lock, so a handler may sleep and be preempted like any kernel task. */
#include "kernel.h"
#include "proc.h"
#include "signal.h"
#include "abi.h"

#define MSR_STAR            0xC0000081
#define MSR_LSTAR           0xC0000082
#define MSR_SFMASK          0xC0000084
#define MSR_FS_BASE         0xC0000100
#define MSR_GS_BASE         0xC0000101
#define MSR_KERNEL_GS_BASE  0xC0000102

#define EFER_SCE            1ull
#define CR0_MP              (1ull << 1)
#define CR0_EM              (1ull << 2)
#define CR0_TS              (1ull << 3)
#define CR0_NE              (1ull << 5)
#define CR4_PAE             (1ull << 5)
#define CR4_MCE             (1ull << 6)
#define CR4_PGE             (1ull << 7)
#define CR4_UMIP            (1ull << 11)
#define CR4_OSFXSR          (1ull << 9)
#define CR4_OSXMMEXCPT      (1ull << 10)
#define CR4_OSXSAVE         (1ull << 18)
#define CR4_SMEP            (1ull << 20)
#define CR4_SMAP            (1ull << 21)

#define XCR0_X87_SSE        3ull
#define XCR0_AVX            4ull
#define FXSAVE_BYTES        512u
#define XSAVE_ALIGN         64u

/* Cleared by syscall on the way in: IF, DF, TF, AC, NT */
#define SFMASK              (0x200u | 0x400u | 0x100u | 0x40000u | 0x4000u)

struct x86_cpu x86_cpus[MAX_CPUS];
uint64_t x86_tsc_hz;
uint8_t  x86_smap;                      /* read by start.S: the CPU has SMAP and it is on */
static uint64_t xcr0;                   /* what XSAVE keeps; 0: no XSAVE, FXSAVE instead */
static uint32_t fp_bytes = FXSAVE_BYTES;

_Static_assert(offsetof(struct x86_cpu, kstack_top) == 8 && offsetof(struct x86_cpu, user_rsp) == 16 &&
               offsetof(struct x86_cpu, irq_stack_top) == 24 && offsetof(struct x86_cpu, id) == 32, "user.S, start.S, arch.c");
_Static_assert(F_WORDS == 22 && F_WORDS <= USER_FRAME_WORDS, "start.S and struct uthread");

void x86_syscall_entry(void);
void x86_set_tss_rsp0(uint64_t top);
void x86_enter_frame(const uint64_t *frame) __attribute__((noreturn));
void x86_percpu_init(unsigned core);
void x86_user_cpu_init(void);
void x86_switch_user_state(struct task *prev, struct task *next);
void x86_syscall(uint64_t *frame);
void x86_user_trap(uint64_t *frame);
void x86_set_kstack(uint64_t top);
bool x86_legacy(struct proc *p, uint64_t number, const uint64_t *frame, uint64_t *nr, long *result);

/* The first thing the kernel does in C: everything that asks for the current task reads through GS */
void x86_percpu_init(unsigned core)
{
    x86_cpus[core].id = core;
    wrmsr(MSR_GS_BASE, (uint64_t)(uintptr_t)&x86_cpus[core]);
    wrmsr(MSR_KERNEL_GS_BASE, 0);       /* the program's, swapped in on the way to ring 3 */
}

static uint64_t read_cr(int n)
{
    uint64_t v;
    if (n == 0) __asm__ volatile("mov %%cr0, %0" : "=r"(v));
    else        __asm__ volatile("mov %%cr4, %0" : "=r"(v));
    return v;
}

/* What each core needs before it can run a program: syscall, SMEP and SMAP where the CPU has them, and the FPU.
 * CR4 is set to exactly what the kernel means, whatever the firmware left there: FSGSBASE stays off (a program
 * must not set the GS base, which the trap entry reads), and UMIP keeps the descriptor tables' addresses from it
 * where the CPU can. */
void x86_user_cpu_init(void)
{
    uint32_t r[4], max;
    cpuid(0, 0, r);
    max = r[0];
    cpuid(1, 0, r);
    bool xsave = (r[2] >> 26) & 1, avx = (r[2] >> 28) & 1, mce = (r[3] >> 7) & 1;
    uint32_t ext = 0, ext_c = 0;
    if (max >= 7) { cpuid(7, 0, r); ext = r[1]; ext_c = r[2]; }

    uint64_t cr0 = (read_cr(0) & ~(CR0_EM | CR0_TS)) | CR0_MP | CR0_NE;
    uint64_t cr4 = CR4_PAE | CR4_PGE | CR4_OSFXSR | CR4_OSXMMEXCPT;     /* PGE: mmu_init() has run */
    if (mce) cr4 |= CR4_MCE;
    if (ext_c & (1u << 2)) cr4 |= CR4_UMIP;
    if (xsave) cr4 |= CR4_OSXSAVE;
    if (ext & (1u << 7)) cr4 |= CR4_SMEP;
    if (ext & (1u << 20)) cr4 |= CR4_SMAP;
    __asm__ volatile("mov %0, %%cr0" : : "r"(cr0));
    __asm__ volatile("mov %0, %%cr4" : : "r"(cr4));
    x86_smap = (cr4 & CR4_SMAP) != 0;
    if (xsave) {
        xcr0 = XCR0_X87_SSE | (avx ? XCR0_AVX : 0);
        __asm__ volatile("xsetbv" : : "c"(0), "a"((uint32_t)xcr0), "d"((uint32_t)(xcr0 >> 32)));
        cpuid(0xd, 0, r);
        fp_bytes = r[1];                /* for what XCR0 enables */
    }

    wrmsr(MSR_EFER, rdmsr(MSR_EFER) | EFER_SCE);
    /* sysret takes CS from STAR[63:48] + 16 and SS from STAR[63:48] + 8 */
    wrmsr(MSR_STAR, ((uint64_t)(SEG_KDATA | 3) << 48) | ((uint64_t)SEG_KCODE << 32));
    wrmsr(MSR_LSTAR, (uint64_t)(uintptr_t)x86_syscall_entry);
    wrmsr(MSR_SFMASK, SFMASK);
}

/* ---- FPU, SSE and AVX ----
 * The kernel is built without them, so the registers always hold the state of the last program that ran here.
 * It is saved when a thread leaves the core and loaded when it gets one, at once: never lazily. */
static void *fp_area(void *state) { return (void *)(((uintptr_t)state + XSAVE_ALIGN - 1) & ~(uintptr_t)(XSAVE_ALIGN - 1)); }

uint32_t x86_fp_bytes(void);
uint64_t x86_fp_features(void);
uint32_t x86_fp_bytes(void) { return fp_bytes; }
uint64_t x86_fp_features(void) { return xcr0; }

void x86_fp_save(void *area);
void x86_fp_restore(const void *area);

/* area: XSAVE_ALIGN aligned, x86_fp_bytes() long */
void x86_fp_save(void *area)
{
    if (xcr0) __asm__ volatile("xsave64 (%0)" : : "r"(area), "a"((uint32_t)xcr0), "d"((uint32_t)(xcr0 >> 32)) : "memory");
    else      __asm__ volatile("fxsave64 (%0)" : : "r"(area) : "memory");
}

void x86_fp_restore(const void *area)
{
    if (xcr0) __asm__ volatile("xrstor64 (%0)" : : "r"(area), "a"((uint32_t)xcr0), "d"((uint32_t)(xcr0 >> 32)) : "memory");
    else      __asm__ volatile("fxrstor64 (%0)" : : "r"(area) : "memory");
}

/* The state a program starts with: registers zero, the control words at their defaults. (An XSAVE header of
 * zeros makes XRSTOR initialise the registers; MXCSR is loaded from the area all the same.) */
static void fp_clear(void *area)
{
    memset(area, 0, fp_bytes);
    *(uint16_t *)area = 0x37f;                          /* FCW */
    *(uint32_t *)((uint8_t *)area + 24) = 0x1f80;       /* MXCSR */
}

/* The running thread's FP and vector registers as a program starts with them: what a signal handler gets, as on
 * Linux (the interrupted state is in its frame) */
void x86_fp_reset(void)
{
    struct uthread *u = uthread_current();
    if (!u->fpstate) return;
    irq_state_t f = arch_irq_save();    /* a task switch saves into the same area */
    fp_clear(fp_area(u->fpstate));
    x86_fp_restore(fp_area(u->fpstate));
    arch_irq_restore(f);
}

bool arch_thread_init(struct uthread *u)
{
    void *st = kmalloc_owner(fp_bytes + XSAVE_ALIGN, OWNER_KERNEL);
    if (!st) return false;
    fp_clear(fp_area(st));
    irq_state_t f = arch_irq_save();    /* a task switch reads the pointer */
    u->fpstate = st;
    arch_irq_restore(f);
    return true;
}

void arch_thread_inherit(struct uthread *u)
{
    u->tls = uthread_current()->tls;
    irq_state_t f = arch_irq_save();
    if (u->fpstate) x86_fp_save(fp_area(u->fpstate));   /* the registers still hold the caller's */
    arch_irq_restore(f);
}

void arch_set_tls(struct uthread *u) { wrmsr(MSR_FS_BASE, u->tls); }

/* Where this thread's traps and system calls start on its kernel stack. Interrupts masked. */
void x86_set_kstack(uint64_t top)
{
    struct uthread *u = uthread_current();
    if (u) u->kstack_top = top;
    x86_set_cpu_kstack(top);
    x86_set_tss_rsp0(top);
}

/* Another task got the core (inside the trap, interrupts off, kernel lock held) */
void x86_switch_user_state(struct task *prev, struct task *next)
{
    struct proc *np = next->proc;
    struct uthread *pt = prev->thread, *nt = next->thread;
    if (pt && pt->fpstate) x86_fp_save(fp_area(pt->fpstate));
    if (nt) {
        wrmsr(MSR_FS_BASE, nt->tls);
        if (nt->fpstate) x86_fp_restore(fp_area(nt->fpstate));
        x86_set_cpu_kstack(nt->kstack_top);
        x86_set_tss_rsp0(nt->kstack_top);
    }
    mm_switch(np && !np->gone ? &np->mem->mm : NULL);    /* not one that is being destroyed (arch_proc_gone) */
}

void arch_proc_enter(struct proc *p)
{
    struct uthread *u = &p->first;
    irq_state_t f = arch_irq_save();
    u->tls = 0;
    wrmsr(MSR_FS_BASE, 0);
    wrmsr(MSR_KERNEL_GS_BASE, 0);
    mm_switch(&p->mem->mm);
    /* cleared here and not only when allocated: the task has been switched out since, and the registers of the
     * core, whoever used them last, were saved into it */
    if (u->fpstate) {
        fp_clear(fp_area(u->fpstate));
        x86_fp_restore(fp_area(u->fpstate));
    }
    arch_irq_restore(f);
}

void arch_proc_gone(struct proc *p)
{
    irq_state_t f = arch_irq_save();
    p->gone = true;                     /* the task may be switched out and in again before the process is freed */
    if (current_task->proc == p) mm_switch(NULL);
    arch_irq_restore(f);
}

bool arch_thread_frame(struct uthread *u, const uint64_t *a, uint64_t sp)
{
    uint64_t pc = a[F_RIP];                     /* 'a' is the frame of the system call */
    if (!sp) sp = a[F_RSP];
    if (pc < USER_BASE || pc >= USER_TOP || sp <= USER_BASE || sp > USER_TOP) return false;
    memcpy(u->frame, a, F_WORDS * sizeof(u->frame[0]));
    u->frame[F_RAX] = 0;
    u->frame[F_RSP] = sp;
    u->frame[F_CS] = SEG_UCODE | 3;             /* never taken from the caller */
    u->frame[F_SS] = SEG_UDATA | 3;
    u->frame[F_RFLAGS] = 0x202;
    return true;
}

void arch_user_start(const uint64_t *frame)
{
    arch_irq_mask();
    x86_set_kstack((uintptr_t)__builtin_frame_address(0) & ~(uintptr_t)15);
    x86_enter_frame(frame);
}

static void leave_user_run(void (*unused)(void *), void *arg)
{
    struct proc *p = arg;
    user_return(p->kctx, (long)p->exit_code);
}

void *arch_proc_leave_frame(struct proc *p)
{
    /* kctx[6] is the kernel stack pointer user_run() was called with: everything below it is given up */
    return arch_stack_init((void *)(uintptr_t)p->kctx[6], leave_user_run, NULL, p);
}

/* ---- system calls ---- */

void x86_syscall(uint64_t *frame)
{
    struct proc *p = proc_current();
    p->syscalls++;
    uint64_t number = frame[F_RAX], x0 = frame[F_RDI];
    uint64_t nr = (uint64_t)abi_from_native((long)number);
    long r;
    frame[F_ERR] = number;                      /* for arch_signal_restart() */
    if ((nr & ABI_UNKNOWN) && x86_legacy(p, number, frame, &nr, &r)) frame[F_RAX] = (uint64_t)r;
    else frame[F_RAX] = (uint64_t)syscall_dispatch(p, nr, frame);
    if (current_task->flags & TF_SIGNAL) signal_deliver(p, frame, nr, x0);
}

/* ---- faults of programs ---- */

static void user_crash(struct proc *p, const char *what, uint64_t cause, uint64_t addr, uint64_t *frame)
{
    if (signal_fault(p, frame, cause, addr)) return;    /* the program's handler takes it */
    kprintf("[proc] %s (pid %d): %s at pc=%p, address %p (error %p), sp=%p: ended\n", current_task->name, p->pid,
            what, (void *)frame[F_RIP], (void *)addr, (void *)frame[F_ERR], (void *)frame[F_RSP]);
    p->hw_fault = !p->refused;          /* not the memory limit */
    task_exit_note(current_task, 128 + 11, EXIT_FAULT, addr);     /* ignored after proc_fault_fatal()'s */
    proc_exit(128 + 11);
}

/* An exception of ring 3 (start.S), on the thread's kernel stack. Entered and left with interrupts off. */
void x86_user_trap(uint64_t *frame)
{
    uint64_t cr2, vec = frame[F_VECTOR], err = frame[F_ERR];
    __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));     /* before interrupts are on: another fault overwrites it */
    arch_irq_on();
    struct proc *p = proc_current();
    if (!p) {                                           /* cannot happen: only processes run in ring 3 */
        kprintf("[proc] trap from user mode in task %d without a process\n", current_task->id);
        task_exit();
    }
    if (vec == 14) {
        bool write = err & 2, exec = err & 16;
        p->faults++;
        if (!(err & 8) && proc_fault(p, cr2, write, exec)) goto out;     /* 8: a reserved bit, nothing to help */
        proc_fault_fatal(p, cr2);       /* logs and records a memory limit, if that was why */
        user_crash(p, exec ? "jump to a bad address" : write ? "write to a bad address" : "read of a bad address",
                   vec | err << 8, cr2, frame);
    } else {
        user_crash(p, arch_trap_name((uint32_t)vec), vec | err << 8, frame[F_RIP], frame);
    }
out:
    arch_irq_mask();
}

/* Linux's AT_HWCAP on x86-64 is what CPUID leaf 1 says in edx */
uint64_t arch_user_hwcap(void)
{
    uint32_t r[4];
    cpuid(1, 0, r);
    return r[3];
}
