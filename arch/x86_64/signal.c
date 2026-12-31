/* The signal frame of Linux on x86-64 (include/signal.h): the address the handler returns to, a ucontext whose
 * machine context holds the registers and points to the FPU/SSE/AVX state, and a siginfo, as a C library and
 * unwinders expect them.
 *
 * Everything in the frame is a user address or a user register, and it is written and read only with
 * copy_to_user() and copy_from_user(). What comes back through rt_sigreturn() is the program's to have
 * changed: the general registers, rsp, rip, the flags a program can set itself, and the FPU state after it has
 * been made harmless (XRSTOR faults in ring 0 on a bad one).
 *
 * A handler without SA_RESTORER returns through a page of the kernel's image that is mapped read-only and
 * executable into the process when it first needs it, as on ARM64 (Linux on x86-64 asks for the restorer). */
#include "kernel.h"
#include "proc.h"
#include "signal.h"

#define TRAMPOLINE      (USER_SYSPAGE + 0x10000ull)
#define L_SA_RESTORER   0x04000000u
#define RED_ZONE        128                 /* below rsp: the program's, the ABI says (leaf functions) */
#define USER_FLAGS      0x40dd5ull          /* CF PF AF ZF SF TF DF OF AC */

/* How Linux describes an XSAVE area in the 48 bytes of the FXSAVE image that software may use, and ends it */
#define FP_MAGIC1       0x46505853u
#define FP_MAGIC2       0x46505845u
#define SW_OFFSET       464
struct fp_sw { uint32_t magic1, extended_size; uint64_t features; uint32_t size, pad[7]; };

struct siginfo_abi { int32_t signo, err, code, pad; uint64_t field[14]; };
struct stack_abi { uint64_t sp; int32_t flags, pad; uint64_t size; };
/* struct sigcontext: its registers in this order */
enum { MC_R8, MC_R9, MC_R10, MC_R11, MC_R12, MC_R13, MC_R14, MC_R15, MC_RDI, MC_RSI, MC_RBP, MC_RBX, MC_RDX, MC_RAX,
       MC_RCX, MC_RSP, MC_RIP, MC_RFLAGS, MC_REGS };
struct frame_abi {
    uint64_t restorer;
    /* ucontext */
    uint64_t uc_flags, uc_link;
    struct stack_abi stack;
    uint64_t regs[MC_REGS];
    uint16_t cs, gs, fs, ss;
    uint64_t err, trapno, oldmask, cr2, fpstate, reserved[8];
    uint64_t sigmask;
    struct siginfo_abi info;
};
_Static_assert(sizeof(struct siginfo_abi) == 128, "Linux's siginfo_t");
_Static_assert(offsetof(struct frame_abi, regs) == 8 + 40, "Linux's ucontext");
_Static_assert(offsetof(struct frame_abi, info) == 8 + 304, "Linux's rt_sigframe");

/* Where each register of the machine context is in the trap frame */
static const uint8_t reg_of[MC_REGS] = { F_R8, F_R9, F_R10, F_R11, F_R12, F_R13, F_R14, F_R15, F_RDI, F_RSI, F_RBP,
                                         F_RBX, F_RDX, F_RAX, F_RCX, F_RSP, F_RIP, F_RFLAGS };

uint32_t x86_fp_bytes(void);
uint64_t x86_fp_features(void);
void x86_fp_save(void *area);
void x86_fp_restore(const void *area);
void x86_fp_reset(void);
void x86_enter_frame(const uint64_t *frame) __attribute__((noreturn));

/* mov $15 (rt_sigreturn), %eax; syscall */
static const uint8_t trampoline[PAGE_SIZE] __attribute__((aligned(4096))) = { 0xb8, 15, 0, 0, 0, 0x0f, 0x05 };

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

static bool user_address(uint64_t a) { return a >= USER_BASE / 2 && a < USER_TOP; }

/* ---- delivery on the way out of an interrupt ----
 * The interrupt's handler runs on the core's stack with the kernel lock held: it can neither write to the user's
 * stack nor sleep. So the saved registers are put aside and the frame is pointed at delivery(), which the
 * interrupt then "returns" to, in the kernel, on the thread's own stack, with interrupts on. */

static void delivery(struct uthread *u)
{
    uint64_t frame[USER_FRAME_WORDS];
    memcpy(frame, u->sig.irq_frame, sizeof(frame));
    signal_deliver_interrupted(proc_current(), frame);
    x86_enter_frame(frame);                         /* nothing is left on this stack but the frame */
}

void signal_interrupt(uint64_t *frame)
{
    if (!(frame[F_CS] & 3)) return;                 /* not to ring 3 */
    struct uthread *u = uthread_current();
    if (!u || !u->sig.interrupt) return;            /* a kernel task's flag, left over */
    memcpy(u->sig.irq_frame, frame, F_WORDS * sizeof(frame[0]));
    u->sig.irq_sp = (uint64_t)(uintptr_t)(frame + F_WORDS);     /* where the thread's kernel stack was */
    frame[F_RIP] = (uint64_t)(uintptr_t)delivery;
    frame[F_RDI] = (uint64_t)(uintptr_t)u;
    frame[F_CS] = SEG_KCODE;
    frame[F_SS] = SEG_KDATA;
    frame[F_RSP] = u->sig.irq_sp - 8;               /* as if delivery() had been called */
    frame[F_RFLAGS] = 0x202;
}

bool arch_signal_fault_info(uint64_t esr, int *sig, int *code)
{
    unsigned vec = esr & 0xff, err = (unsigned)(esr >> 8);
    *sig = 11 /* SIGSEGV */, *code = 0x80 /* SI_KERNEL */;
    switch (vec) {
    case 0: *sig = 8, *code = 1; break;             /* divide error: SIGFPE */
    case 16: case 19: *sig = 8, *code = 0; break;   /* x87, SIMD */
    case 1: case 3: *sig = 5; break;                /* SIGTRAP */
    case 6: *sig = 4, *code = 1; break;             /* SIGILL */
    case 17: *sig = 7, *code = 1; break;            /* alignment check: SIGBUS */
    case 14: *code = err & 1 ? 2 : 1; break;        /* SEGV_ACCERR : SEGV_MAPERR */
    }
    return vec == 14;                               /* CR2 is written by page faults only */
}

/* The frame, the FPU state above it with its end mark, and what aligning both can cost */
uint64_t arch_signal_stack_min(void) { return (sizeof(struct frame_abi) + x86_fp_bytes() + 4 + 63 + 15 + 8 + 15) & ~15ull; }
uint64_t arch_signal_sp(const uint64_t *frame) { return frame[F_RSP]; }
uint64_t arch_signal_pc(const uint64_t *frame) { return frame[F_RIP]; }
long arch_signal_result(const uint64_t *frame) { return (long)frame[F_RAX]; }
uint64_t arch_signal_arg(const uint64_t *frame, int n) { return frame[n]; }   /* F_RDI.. are the arguments */

void arch_signal_restart(uint64_t *frame, uint64_t x0)
{
    frame[F_RDI] = x0;
    frame[F_RAX] = frame[F_ERR];                /* the number as the program passed it (x86_syscall) */
    frame[F_RIP] -= 2;                          /* the syscall instruction again */
}

/* The thread's FPU state as it is now, written to the user's stack at 'at' in Linux's format */
static bool put_fpstate(struct proc *p, uint64_t at, uint32_t size)
{
    uint8_t *mem = kmalloc(size + 64);
    if (!mem) return false;
    uint8_t *area = (uint8_t *)(((uintptr_t)mem + 63) & ~(uintptr_t)63);
    memset(area, 0, size);
    irq_state_t irq = arch_irq_save();                          /* this core's registers are this thread's */
    x86_fp_save(area);
    arch_irq_restore(irq);
    bool ext = x86_fp_features() != 0;
    struct fp_sw sw = { ext ? FP_MAGIC1 : 0, size + 4, x86_fp_features(), size, { 0 } };
    memcpy(area + SW_OFFSET, &sw, sizeof(sw));
    uint32_t magic2 = FP_MAGIC2;
    bool ok = !copy_to_user(p, at, area, size) && (!ext || !copy_to_user(p, at + size, &magic2, sizeof(magic2)));
    kfree(mem);
    return ok;
}

/* Load the FPU state the frame points to. What XRSTOR would fault on is taken out: unknown features in the
 * header, the header's reserved bytes, reserved bits of MXCSR. */
static bool get_fpstate(struct proc *p, uint64_t at)
{
    uint32_t size = x86_fp_bytes();
    uint8_t *mem = kmalloc(size + 64);
    if (!mem) return false;
    uint8_t *area = (uint8_t *)(((uintptr_t)mem + 63) & ~(uintptr_t)63);
    bool ok = !copy_from_user(p, area, at, size);
    if (ok) {
        uint32_t *mxcsr = (uint32_t *)(area + 24);
        *mxcsr &= 0xffbf;
        if (x86_fp_features()) {
            uint64_t *header = (uint64_t *)(area + 512);
            header[0] &= x86_fp_features();
            memset(header + 1, 0, 56);
        }
        irq_state_t irq = arch_irq_save();
        x86_fp_restore(area);
        arch_irq_restore(irq);
    }
    kfree(mem);
    return ok;
}

bool arch_signal_frame(struct proc *p, uint64_t *frame, int sig, const struct sig_info *info,
                       const struct sig_action *act, uint64_t old_mask, uint64_t sp,
                       uint64_t altsp, uint64_t altsize)
{
    uint64_t back = (act->flags & L_SA_RESTORER) ? act->restorer : trampoline_of(p);
    if (!back) return false;
    uint64_t top = sp ? sp : frame[F_RSP] - RED_ZONE;
    uint32_t fp_size = x86_fp_bytes();
    uint64_t fp_at = (top - fp_size - 4) & ~63ull;
    uint64_t at = ((fp_at - sizeof(struct frame_abi)) & ~15ull) - 8;    /* the handler's rsp: as after a call */
    if (!user_address(at) || !user_address(top - 1) || at > top) return false;
    /* A handler on the alternate stack, this one or one it interrupts: the frame has to fit in it */
    if (altsize && top > altsp && top <= altsp + altsize && at < altsp) return false;

    struct frame_abi f;
    memset(&f, 0, sizeof(f));
    f.restorer = back;
    f.stack = (struct stack_abi){ altsp, altsize ? 0 : 2 /* SS_DISABLE */, 0, altsize };
    for (int i = 0; i < MC_REGS; i++) f.regs[i] = frame[reg_of[i]];
    f.cs = SEG_UCODE | 3;
    f.ss = SEG_UDATA | 3;
    f.oldmask = old_mask;
    f.sigmask = old_mask;
    f.cr2 = info->addr;
    f.fpstate = fp_at;
    f.info.signo = sig;
    f.info.code = info->code;
    if (sig == 11 || sig == 7 || sig == 4 || sig == 8 || sig == 5) f.info.field[0] = info->addr;
    else {
        f.info.field[0] = (uint64_t)(uint32_t)info->pid | (uint64_t)info->uid << 32;
        f.info.field[1] = (uint32_t)info->status;
    }
    if (!put_fpstate(p, fp_at, fp_size) || copy_to_user(p, at, &f, sizeof(f))) return false;
    x86_fp_reset();                                             /* the frame has them: rt_sigreturn gives them back */

    frame[F_RDI] = (uint64_t)sig;
    frame[F_RSI] = at + offsetof(struct frame_abi, info);
    frame[F_RDX] = at + offsetof(struct frame_abi, uc_flags);
    frame[F_RAX] = 0;
    frame[F_RSP] = at;
    frame[F_RIP] = act->handler < USER_TOP ? act->handler : 0;
    frame[F_RFLAGS] &= ~0x400ull;                               /* DF: the ABI wants it clear */
    return true;
}

bool arch_signal_return(struct proc *p, uint64_t *frame, uint64_t *mask)
{
    uint64_t at = frame[F_RSP] - 8;             /* the handler's return popped the restorer's address */
    struct frame_abi f;
    if (!user_address(at) || copy_from_user(p, &f, at, sizeof(f))) return false;
    if (f.regs[MC_RIP] >= USER_TOP || f.regs[MC_RSP] >= USER_TOP) return false;
    if (f.fpstate && (!user_address(f.fpstate) || !get_fpstate(p, f.fpstate))) return false;
    uint64_t flags = frame[F_RFLAGS];
    for (int i = 0; i < MC_REGS; i++) frame[reg_of[i]] = f.regs[i];
    frame[F_RFLAGS] = (flags & ~USER_FLAGS) | (f.regs[MC_RFLAGS] & USER_FLAGS);     /* never IF, IOPL or NT */
    *mask = f.sigmask;
    return true;
}
