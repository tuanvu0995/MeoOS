/* lwIP OS layer: semaphores, mailboxes and threads mapped onto the MeoOS kernel */
#include "lwip/sys.h"
#include "lwip/err.h"

/* errno, one per task (the macro is in arch/cc.h): indexed by the task's slot, which the current task cannot lose
 * while it runs. A value left by an earlier task in the slot does not matter: errno is only read after a call
 * that failed and set it. */
static int task_errno[MAX_SLOTS];
int *net_errno_location(void) { return &task_errno[current_task->id]; }

/* For code built without lwIP's headers that declares "extern int errno" (include/libc/errno.h). Nothing reads it. */
#undef errno
int errno;

void *calloc(size_t n, size_t size)
{
    void *p = malloc(n * size);
    if (p) memset(p, 0, n * size);
    return p;
}

void sys_init(void) { }
u32_t sys_now(void) { return ticks; }
sys_prot_t sys_arch_protect(void) { return arch_irq_save(); }
void sys_arch_unprotect(sys_prot_t p) { arch_irq_restore(p); }

err_t sys_sem_new(sys_sem_t *sem, u8_t count)
{
    *sem = malloc(sizeof(sem_t));
    if (!*sem) return ERR_MEM;
    sem_init(*sem, count);
    return ERR_OK;
}

void sys_sem_free(sys_sem_t *sem) { free(*sem); *sem = NULL; }
void sys_sem_signal(sys_sem_t *sem) { sem_post(*sem); }

u32_t sys_arch_sem_wait(sys_sem_t *sem, u32_t timeout)
{
    u32_t start = ticks;
    if (!sem_wait_timeout(*sem, timeout)) return SYS_ARCH_TIMEOUT;
    return ticks - start;
}

/* ---- mutex ----
 * lwIP has one that matters: the core lock (lock_tcpip_core), which every socket call takes while it works
 * on the stack's data. A task that is ended while it holds it would leave it taken for ever: the TCP/IP task
 * and every user of a socket would wait, and so would whoever collects the dead task and closes its sockets.
 * So the holder is inside a no-kill section (kernel/sched.c, task_nokill_enter): a kill that arrives is
 * carried out at the unlock. lwIP holds the lock only for work that does not wait (before it waits for the
 * network, in connect, send and close, it unlocks), so the kill is postponed for the length of one such
 * step, not longer. Entered before the wait for the lock, so that there is no moment at which the task owns
 * the lock and can still be ended. */
err_t sys_mutex_new(sys_mutex_t *mutex)
{
    *mutex = malloc(sizeof(sem_t));
    if (!*mutex) return ERR_MEM;
    sem_init(*mutex, 1);
    return ERR_OK;
}

void sys_mutex_free(sys_mutex_t *mutex) { free(*mutex); *mutex = NULL; }

void sys_mutex_lock(sys_mutex_t *mutex)
{
    task_nokill_enter();
    sem_wait(*mutex);
}

void sys_mutex_unlock(sys_mutex_t *mutex)
{
    sem_post(*mutex);
    task_nokill_leave();
}

/* ---- mailbox: a bounded queue of pointers ----
 * The queue itself (msg, head, count) is the truth and only changes with interrupts masked, each change in one
 * step. The two semaphores are wake-up calls, not counts that have to match: a task that is ended between
 * being woken and doing its step cannot leave the mailbox believing in a message that is not there or in a
 * free place that is taken; the worst is one wake-up too many or too few, and every waiter looks at the queue
 * again after a wake-up or after WAIT_SLICE at the latest. */
#define MBOX_MAX   1024
#define WAIT_SLICE 1000         /* ms: a waiter that missed its wake-up looks again after this long (one wake-up a second per idle waiter) */
struct sys_mbox {
    int head, count, size;
    sem_t items, space;
    void *msg[];                /* 'size' places */
};

err_t sys_mbox_new(sys_mbox_t *mbox, int size)
{
    if (size <= 0 || size > MBOX_MAX) size = MBOX_MAX;
    struct sys_mbox *m = malloc(sizeof(*m) + (size_t)size * sizeof(void *));
    if (!m) return ERR_MEM;
    m->head = m->count = 0;
    m->size = size;
    sem_init(&m->items, 0);
    sem_init(&m->space, 0);
    *mbox = m;
    return ERR_OK;
}

void sys_mbox_free(sys_mbox_t *mbox) { free(*mbox); *mbox = NULL; }

/* Append if there is room. One step: the message is in the queue, or nothing happened. */
static bool put(struct sys_mbox *m, void *msg)
{
    irq_state_t f = arch_irq_save();
    bool ok = m->count < m->size;
    if (ok) {
        m->msg[(m->head + m->count) % m->size] = msg;
        m->count++;
        if (m->space.count > 0) m->space.count--;       /* the wake-up for this place is used up */
    }
    arch_irq_restore(f);
    if (ok) sem_post(&m->items);
    return ok;
}

/* Take the oldest message if there is one */
static bool take(struct sys_mbox *m, void **msg)
{
    void *p = NULL;
    irq_state_t f = arch_irq_save();
    bool ok = m->count > 0;
    if (ok) {
        p = m->msg[m->head];
        m->head = (m->head + 1) % m->size;
        m->count--;
        if (m->items.count > 0) m->items.count--;
    }
    arch_irq_restore(f);
    if (ok) {
        if (msg) *msg = p;
        sem_post(&m->space);
    }
    return ok;
}

void sys_mbox_post(sys_mbox_t *mbox, void *msg)
{
    while (!put(*mbox, msg)) sem_wait_timeout(&(*mbox)->space, WAIT_SLICE);
}

err_t sys_mbox_trypost(sys_mbox_t *mbox, void *msg) { return put(*mbox, msg) ? ERR_OK : ERR_MEM; }
err_t sys_mbox_trypost_fromisr(sys_mbox_t *mbox, void *msg) { return sys_mbox_trypost(mbox, msg); }

u32_t sys_arch_mbox_fetch(sys_mbox_t *mbox, void **msg, u32_t timeout)
{
    struct sys_mbox *m = *mbox;
    u32_t start = ticks;
    for (;;) {
        if (take(m, msg)) return ticks - start;
        u32_t gone = ticks - start, wait = WAIT_SLICE;
        if (timeout) {
            if (gone >= timeout) return SYS_ARCH_TIMEOUT;
            if (timeout - gone < wait) wait = timeout - gone;
        }
        sem_wait_timeout(&m->items, wait);
    }
}

u32_t sys_arch_mbox_tryfetch(sys_mbox_t *mbox, void **msg) { return take(*mbox, msg) ? 0 : SYS_MBOX_EMPTY; }

sys_thread_t sys_thread_new(const char *name, lwip_thread_fn fn, void *arg, int stacksize, int prio)
{
    int id = task_create(name, fn, arg, (uint32_t)stacksize, prio, NULL);
    task_mark_essential(id);                /* "tcpip" */
    return id;
}
