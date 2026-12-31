/* Exception and interrupt entry for x86-64. Runs on the interrupt stack with interrupts off. */
#include "kernel.h"
#include "irqstat.h"
#include "reliab.h"
#include "bootinfo.h"
#include "proc.h"
#include "signal.h"
#include "igd_guard.h"
#include "kmod.h"

void x86_switch_user_state(struct task *prev, struct task *next);

const char *arch_trap_name(uint32_t vec)
{
    static const char *const names[] = {
        "divide error", "debug", "NMI", "breakpoint", "overflow", "bound range", "invalid opcode",
        "device not available (FPU/SSE)", "double fault", "coprocessor overrun", "invalid TSS",
        "segment not present", "stack fault", "general protection fault", "page fault", "reserved",
        "x87 error", "alignment check", "machine check", "SIMD error" };
    return vec < sizeof(names) / sizeof(names[0]) ? names[vec] : "unknown";
}

#define RFLAGS_IF 0x200                 /* interrupts on in the saved state */

void arch_print_interrupted(void)
{
    uint64_t *f = this_cpu()->irq_frame;
    if (f) kprintf("pc=%p sp=%p flags=%p", (void *)f[F_RIP], (void *)f[F_RSP], (void *)f[F_RFLAGS]);
}

/* Runs with interrupts masked and the kernel lock held (include/smp.h): taken here when the interrupted
 * code had interrupts on, released when the code returned to has them on. Before the scheduler exists
 * (no current task) the boot core holds the lock throughout and there is no per-core data yet. */
void trap_handler(uint64_t vec, uint64_t *frame)
{
    if (vec == VEC_TLB) {                                                /* the sender holds the kernel lock */
        irqstat_count(VEC_TLB - VEC_IRQ0, true);
        arch_spin_poll();
        x86_ipi_ack();
        return;
    }
    if (vec == VEC_PARK) x86_park();
    igd_guard_tick();                   /* before the lock: it may never be free again */
    if (frame[F_RFLAGS] & RFLAGS_IF) kernel_lock();
    struct cpu *c = current_task ? this_cpu() : NULL;
    if (vec >= VEC_IRQ0 && vec < VEC_IRQ0 + VEC_IRQS) {
        if (c) { c->in_irq++; c->irq_frame = frame; }
        platform_irq((unsigned)vec - VEC_IRQ0);
        if (c) { c->irq_frame = NULL; c->in_irq--; }
    } else if (vec == VEC_YIELD) {
        if (c) c->resched = 1;
    } else {
        uint64_t cr2;
        __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));
        if (!current_task || fault_is_kernel()) bootcon_take();
        kprintf("\n*** EXCEPTION %s (vector %u, error 0x%x) in task %d (%s)\n", arch_trap_name((uint32_t)vec),
                (unsigned)vec, (unsigned)frame[F_ERR], current_task ? current_task->id : -1,
                current_task ? current_task->name : "boot");
        kprintf("    pc=%p addr=%p sp=%p flags=%p\n", (void *)frame[F_RIP], (void *)cr2,
                (void *)frame[F_RSP], (void *)frame[F_RFLAGS]);
        kprintf("    rax=%p rdi=%p rsi=%p rdx=%p\n", (void *)frame[F_RAX], (void *)frame[F_RDI],
                (void *)frame[F_RSI], (void *)frame[F_RDX]);
        if (!current_task) for (;;) __asm__ volatile("cli\n\thlt");     /* fault during boot: nothing to return to */
        crash_save((uint32_t)vec, frame[F_RIP], frame[F_RBP], frame[F_RSP], cr2);
#ifdef CONFIG_MODULES
        modules_fault(frame[F_RIP], frame[F_RSP]);
#endif
        task_fault();
    }
    if (c && c->resched) {
        struct task *prev = current_task;
        sched_pick();
        if (current_task != prev) x86_switch_user_state(prev, current_task);
    }
    if (current_task) {
        frame = current_task->sp;                   /* the frame being resumed (possibly another task's) */
        if (current_task->flags & TF_SIGNAL) signal_interrupt(frame);       /* a signal for a thread in ring 3 */
    }
    if (frame[F_RFLAGS] & RFLAGS_IF) kernel_unlock();
}
