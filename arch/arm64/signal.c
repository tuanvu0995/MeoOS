/* The signal frame of Linux on arm64 (include/signal.h): siginfo, then a ucontext whose machine context holds
 * the registers and an fpsimd_context, as a C library and unwinders expect them.
 *
 * Everything in the frame is a user address or a user register, and it is written and read only with
 * copy_to_user() and copy_from_user(). What comes back through rt_sigreturn() is the program's to have
 * changed: only x0-x30, sp, pc, the four condition flags and the FP/SIMD registers are taken from it.
 *
 * A handler without SA_RESTORER returns through a page of the kernel's image that is mapped read-only and
 * executable into the process when it first needs it. */
#include "kernel.h"
#include "proc.h"
#include "c3os_syscall.h"
#include "signal.h"

#define TRAMPOLINE      (USER_SYSPAGE + 0x10000ull)
#define L_SA_RESTORER   0x04000000u
#define FPSIMD_MAGIC    0x46508001u
#define NZCV            0xf0000000ull
#define RESERVED_BYTES  4096

/* mov x8, #139 (rt_sigreturn); svc #0 */
static const uint32_t trampoline[PAGE_SIZE / 4] __attribute__((aligned(4096))) = { 0xd2801168u, 0xd4000001u };

struct siginfo_abi { int32_t signo, err, code, pad; uint64_t field[14]; };
struct stack_abi { uint64_t sp; int32_t flags, pad; uint64_t size; };
struct frame_abi {
    struct siginfo_abi info;
    /* ucontext */
    uint64_t uc_flags, uc_link;
    struct stack_abi stack;
    uint64_t sigmask;
    uint8_t  unused[128 - 8];
    uint64_t pad0;                              /* the machine context is aligned to 16 */
    /* sigcontext */
    uint64_t fault_address, regs[31], sp, pc, pstate, pad1;
};
_Static_assert(sizeof(struct siginfo_abi) == 128, "Linux's siginfo_t");
_Static_assert(offsetof(struct frame_abi, fault_address) == 128 + 176, "Linux's ucontext");
_Static_assert(sizeof(struct frame_abi) == 128 + 176 + 288, "the reserved area follows");

struct fpsimd_abi { uint32_t magic, size, fpsr, fpcr; uint8_t vregs[512]; };
_Static_assert(sizeof(struct fpsimd_abi) == 528, "Linux's fpsimd_context");

/* As fp_save() lays them out (start.S) */
struct fp_state { uint8_t vregs[512]; uint64_t fpsr, fpcr; };

void fp_save(void *state);
void fp_restore(const void *state);

#define FRAME_BYTES (sizeof(struct frame_abi) + RESERVED_BYTES)

/* The trampoline's address in p, or 0 without memory */
static uint64_t trampoline_of(struct proc *p)
{
    int prot;
    bool locked = proc_mm_lock(p);
    uint64_t at = TRAMPOLINE;
    if (!mm_lookup(&p->mem->mm, TRAMPOLINE, &prot) &&
        mm_map(&p->mem->mm, TRAMPOLINE, (void *)(uintptr_t)trampoline, MM_R | MM_X | MM_KEEP)) at = 0;
    proc_mm_unlock(p, locked);
    return at;
}

static bool user_address(uint64_t a) { return a >= USER_BASE && a < USER_TOP; }

/* ---- delivery on the way out of an interrupt ----
 * The interrupt's handler runs on the core's stack with the kernel lock held: it can neither write to the user's
 * stack nor sleep. So the saved registers are put aside and the frame is pointed at delivery(), which the
 * interrupt then "returns" to, in the kernel, on the thread's own stack, with interrupts on. */

/* Leave for user mode with the registers of `frame`, giving back the kernel stack down to `top` */
__attribute__((noreturn)) void signal_resume(const uint64_t *frame, uint64_t top);
__asm__(".pushsection .text\n"
        ".global signal_resume\n"
        "signal_resume:\n"
        "    msr     daifset, #2\n"              /* `frame` lies below `top`: nothing may run on the stack now */
        "    mov     sp, x1\n"
        "    b       arch_user_start\n"
        ".popsection\n");

static void delivery(struct uthread *u)
{
    uint64_t frame[USER_FRAME_WORDS];
    memcpy(frame, u->sig.irq_frame, sizeof(frame));
    uint64_t top = u->sig.irq_sp;
    signal_deliver_interrupted(proc_current(), frame);
    signal_resume(frame, top);
}

void signal_interrupt(uint64_t *frame)
{
    if (frame[F_SPSR] & 0xf) return;                /* not to user mode (EL0t is 0) */
    struct uthread *u = uthread_current();
    if (!u || !u->sig.interrupt) return;            /* a kernel task's flag, left over */
    memcpy(u->sig.irq_frame, frame, sizeof(u->sig.irq_frame));
    u->sig.irq_sp = (uint64_t)(uintptr_t)(frame + F_WORDS);     /* where the thread's kernel stack was */
    uint64_t spsr = 0x5, mmfr1;                     /* EL1h, interrupts on */
    __asm__ volatile("mrs %0, id_aa64mmfr1_el1" : "=r"(mmfr1));
    if ((mmfr1 >> 20) & 15) spsr |= 1ull << 22;     /* PAN stays on, where the CPU has it */
    frame[F_X0] = (uint64_t)(uintptr_t)u;
    frame[F_ELR] = (uint64_t)(uintptr_t)delivery;
    frame[F_SPSR] = spsr;
}

bool arch_signal_fault_info(uint64_t esr, int *sig, int *code)
{
    uint32_t ec = (uint32_t)(esr >> 26) & 0x3f;
    *sig = 4 /* SIGILL */, *code = 1;
    if (ec == 0x20 || ec == 0x24) {                     /* instruction / data abort */
        unsigned fsc = (unsigned)esr & 0x3f;
        *sig = fsc == 0x21 ? 7 /* SIGBUS */ : 11 /* SIGSEGV */;         /* 0x21: alignment */
        *code = *sig == 11 && (fsc & 0x3c) == 0x0c ? 2 : 1;             /* SEGV_ACCERR : SEGV_MAPERR */
    } else if (ec == 0x22 || ec == 0x26) *sig = 7;
    else if (ec == 0x3c) *sig = 5;                      /* SIGTRAP */
    else if (ec == 0x2c) *sig = 8;                      /* SIGFPE */
    /* The fault address register is written by aborts and a misaligned pc only: else it holds an older one */
    return ec == 0x20 || ec == 0x24 || ec == 0x22;
}

uint64_t arch_signal_stack_min(void) { return FRAME_BYTES + 32; }     /* and what aligning it can cost */
uint64_t arch_signal_sp(const uint64_t *frame) { return frame[F_SP0]; }
uint64_t arch_signal_pc(const uint64_t *frame) { return frame[F_ELR]; }
long arch_signal_result(const uint64_t *frame) { return (long)frame[F_X0]; }
uint64_t arch_signal_arg(const uint64_t *frame, int n) { return frame[n]; }

void arch_signal_restart(uint64_t *frame, uint64_t x0)
{
    frame[F_X0] = x0;
    frame[F_ELR] -= 4;                          /* the svc instruction again */
}

bool arch_signal_frame(struct proc *p, uint64_t *frame, int sig, const struct sig_info *info,
                       const struct sig_action *act, uint64_t old_mask, uint64_t sp,
                       uint64_t altsp, uint64_t altsize)
{
    uint64_t back = (act->flags & L_SA_RESTORER) ? act->restorer : trampoline_of(p);
    if (!back) return false;
    uint64_t top = (sp ? sp : frame[F_SP0]) & ~15ull;
    uint64_t record = top - 16;                                 /* x29, x30: for who walks the stack */
    uint64_t at = (record - FRAME_BYTES) & ~15ull;
    if (!user_address(at) || !user_address(top - 1)) return false;
    /* A handler on the alternate stack, this one or one it interrupts: the frame has to fit in it */
    if (altsize && top > altsp && top <= altsp + altsize && at < altsp) return false;

    struct frame_abi f;
    memset(&f, 0, sizeof(f));
    f.info.signo = sig;
    f.info.code = info->code;
    if (sig == 11 || sig == 7 || sig == 4 || sig == 8 || sig == 5) f.info.field[0] = info->addr;
    else {
        f.info.field[0] = (uint64_t)(uint32_t)info->pid | (uint64_t)info->uid << 32;
        f.info.field[1] = (uint32_t)info->status;
    }
    f.stack = (struct stack_abi){ altsp, altsize ? 0 : 2 /* SS_DISABLE */, 0, altsize };
    f.sigmask = old_mask;
    f.fault_address = info->addr;
    memcpy(f.regs, frame, sizeof(f.regs));
    f.sp = frame[F_SP0];
    f.pc = frame[F_ELR];
    f.pstate = frame[F_SPSR] & NZCV;

    struct fp_state live;
    irq_state_t irq = arch_irq_save();                          /* this core's registers are this thread's */
    fp_save(&live);
    arch_irq_restore(irq);
    struct fpsimd_abi fp = { FPSIMD_MAGIC, sizeof(fp), (uint32_t)live.fpsr, (uint32_t)live.fpcr, { 0 } };
    memcpy(fp.vregs, live.vregs, sizeof(fp.vregs));

    uint64_t chain[2] = { frame[F_X29], frame[F_LR] };
    uint64_t end[2] = { 0, 0 };                                 /* the record that ends the reserved area */
    if (copy_to_user(p, record, chain, sizeof(chain)) || copy_to_user(p, at, &f, sizeof(f)) ||
        copy_to_user(p, at + sizeof(f), &fp, sizeof(fp)) || copy_to_user(p, at + sizeof(f) + sizeof(fp), end, sizeof(end)))
        return false;

    frame[F_X0] = (uint64_t)sig;
    frame[F_X1] = at;                                           /* siginfo */
    frame[F_X2] = at + sizeof(struct siginfo_abi);              /* ucontext */
    frame[F_X29] = record;
    frame[F_LR] = back;
    frame[F_SP0] = at;
    frame[F_ELR] = act->handler;
    return true;
}

bool arch_signal_return(struct proc *p, uint64_t *frame, uint64_t *mask)
{
    uint64_t at = frame[F_SP0];
    struct frame_abi f;
    if ((at & 15) || !user_address(at) || copy_from_user(p, &f, at, sizeof(f))) return false;
    if (!user_address(f.pc) || (f.pc & 3) || !user_address(f.sp) || (f.sp & 15)) return false;

    struct fpsimd_abi fp;
    if (copy_from_user(p, &fp, at + sizeof(f), sizeof(fp))) return false;
    if (fp.magic == FPSIMD_MAGIC && fp.size == sizeof(fp)) {
        struct fp_state live;
        memcpy(live.vregs, fp.vregs, sizeof(live.vregs));
        live.fpsr = fp.fpsr;
        live.fpcr = fp.fpcr;
        irq_state_t irq = arch_irq_save();
        fp_restore(&live);
        arch_irq_restore(irq);
    }
    memcpy(frame, f.regs, sizeof(f.regs));
    frame[F_SP0] = f.sp;
    frame[F_ELR] = f.pc;
    frame[F_SPSR] = (frame[F_SPSR] & ~NZCV) | (f.pstate & NZCV);     /* never the mode or the interrupt mask */
    *mask = f.sigmask;
    return true;
}
