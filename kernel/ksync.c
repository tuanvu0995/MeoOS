#include "ksync.h"

bool sem_take(sem_t *s, uint32_t timeout_ms)
{
    if (timeout_ms == WAIT_FOREVER) { sem_wait(s); return true; }
    if (timeout_ms) return sem_wait_timeout(s, timeout_ms);
    irq_state_t f = arch_irq_save();
    bool ok = s->count > 0;
    if (ok) s->count--;
    arch_irq_restore(f);
    return ok;
}

/* ---- queue ---- */
struct kqueue {
    uint8_t *buf;
    uint32_t item, length, head, count;
    sem_t items, space;
};

struct kqueue *kq_create(uint32_t length, uint32_t item_size)
{
    struct kqueue *q = kmalloc_owner(sizeof(*q) + (size_t)length * item_size, OWNER_KERNEL);
    if (!q) return NULL;
    q->buf = (uint8_t *)(q + 1);
    q->item = item_size;
    q->length = length;
    q->head = q->count = 0;
    sem_init(&q->items, 0);
    sem_init(&q->space, (int)length);
    return q;
}

void kq_delete(struct kqueue *q) { kfree(q); }

bool kq_send(struct kqueue *q, const void *item, uint32_t timeout_ms, bool to_front)
{
    if (!sem_take(&q->space, timeout_ms)) return false;
    irq_state_t f = arch_irq_save();
    uint32_t slot;
    if (to_front) { q->head = (q->head + q->length - 1) % q->length; slot = q->head; }
    else slot = (q->head + q->count) % q->length;
    memcpy(q->buf + slot * q->item, item, q->item);
    q->count++;
    arch_irq_restore(f);
    sem_post(&q->items);
    return true;
}

bool kq_recv(struct kqueue *q, void *item, uint32_t timeout_ms)
{
    if (!sem_take(&q->items, timeout_ms)) return false;
    irq_state_t f = arch_irq_save();
    memcpy(item, q->buf + q->head * q->item, q->item);
    q->head = (q->head + 1) % q->length;
    q->count--;
    arch_irq_restore(f);
    sem_post(&q->space);
    return true;
}

uint32_t kq_count(struct kqueue *q) { return q->count; }

/* ---- recursive mutex ---- */
void rmutex_init(struct rmutex *m)
{
    sem_init(&m->sem, 1);
    m->owner = NULL;
    m->depth = 0;
}

/* owner and owner_serial name one exact task only as a pair, so they are written and read together with
 * interrupts masked: a waiter that saw the new owner with the previous owner's serial would take the lock
 * of a live task for a dead one's and take it over. */
static void set_owner(struct rmutex *m, struct task *t)
{
    irq_state_t f = arch_irq_save();
    m->owner = t;
    m->owner_serial = t ? t->serial : 0;
    if (t) t->rmutexes++;
    else if (!--current_task->rmutexes) current_task->lent = 0;     /* the last one given back: the loan ends */
    arch_irq_restore(f);
}

/* Priority inheritance: the live owner runs at the caller's level at least while it holds the lock, so a task
 * of a lower priority that holds it among busy ones does not keep the caller waiting (docs/kernel/scheduler.md). */
static void lend_owner(struct rmutex *m)
{
    irq_state_t f = arch_irq_save();
    struct task *o = m->owner;
    if (o && o != current_task && task_alive(o->id, m->owner_serial)) task_lend(o);
    arch_irq_restore(f);
}

/* Take over the lock of an owner that is dead. The check and the claim are one step: of two waiters
 * that both find the owner dead, only one may get the lock. */
static bool take_over(struct rmutex *m)
{
    irq_state_t f = arch_irq_save();
    struct task *o = m->owner;
    bool dead = o && !task_alive(o->id, m->owner_serial);
    if (dead) {
        m->owner = current_task;
        m->owner_serial = current_task->serial;
        current_task->rmutexes++;
    }
    arch_irq_restore(f);
    return dead;
}

void rmutex_lock(struct rmutex *m)
{
    task_nokill_enter();        /* a kill waits until the lock is released: see task_nokill_enter() */
    if (m->owner == current_task && m->owner_serial == current_task->serial) { m->depth++; return; }
    /* A task that faulted while it held the lock can never release it: take the lock over
     * instead of waiting for ever. */
    for (lend_owner(m); !sem_wait_timeout(&m->sem, 100); lend_owner(m))
        if (take_over(m)) { m->depth = 1; return; }
    set_owner(m, current_task);
    m->depth = 1;
}

bool rmutex_lock_timeout(struct rmutex *m, uint32_t timeout_ms)
{
    task_nokill_enter();
    if (m->owner == current_task && m->owner_serial == current_task->serial) { m->depth++; return true; }
    lend_owner(m);
    for (uint32_t waited = 0; !sem_wait_timeout(&m->sem, 100); waited += 100, lend_owner(m)) {
        if (take_over(m)) { m->depth = 1; return true; }
        if (waited + 100 >= timeout_ms) { task_nokill_leave(); return false; }
    }
    set_owner(m, current_task);
    m->depth = 1;
    return true;
}

bool rmutex_trylock(struct rmutex *m)
{
    task_nokill_enter();
    if (m->owner == current_task && m->owner_serial == current_task->serial) { m->depth++; return true; }
    if (sem_take(&m->sem, 0)) set_owner(m, current_task);
    else if (!take_over(m)) { task_nokill_leave(); return false; }
    m->depth = 1;
    return true;
}

void rmutex_unlock(struct rmutex *m)
{
    if (m->owner != current_task) return;
    if (--m->depth == 0) {
        set_owner(m, NULL);
        sem_post(&m->sem);
    }
    task_nokill_leave();
}

/* ---- timers ---- */
static struct ktimer *timers;       /* sorted by expiry */
static sem_t timer_wake;

static void unlink_timer(struct ktimer *t)
{
    for (struct ktimer **p = &timers; *p; p = &(*p)->next)
        if (*p == t) { *p = t->next; break; }
    t->active = false;
}

static void link_timer(struct ktimer *t)
{
    struct ktimer **p = &timers;
    while (*p && (*p)->expire <= t->expire) p = &(*p)->next;
    t->next = *p;
    *p = t;
    t->active = true;
}

void ktimer_start(struct ktimer *t, uint64_t delay_us, bool periodic)
{
    irq_state_t f = arch_irq_save();
    if (t->active) unlink_timer(t);
    t->expire = platform_time_us() + delay_us;
    t->period = periodic ? (delay_us ? delay_us : 1000) : 0;
    link_timer(t);
    arch_irq_restore(f);
    sem_post(&timer_wake);
}

void ktimer_stop(struct ktimer *t)
{
    irq_state_t f = arch_irq_save();
    if (t->active) unlink_timer(t);
    arch_irq_restore(f);
}

static void timer_task(void *arg)
{
    for (;;) {
        void (*fn)(void *) = NULL;
        void *fn_arg = NULL;
        uint64_t until = 0;
        irq_state_t f = arch_irq_save();
        uint64_t now = platform_time_us();
        struct ktimer *t = timers;
        if (t && t->expire <= now) {
            unlink_timer(t);
            fn = t->fn;
            fn_arg = t->arg;
            if (t->period) {                /* on its own schedule: a late run does not move the next ones */
                t->expire += t->period;
                if (t->expire <= now) t->expire = now + t->period;
                link_timer(t);
            }
        } else if (t) {
            until = t->expire;
        }
        arch_irq_restore(f);
        if (fn) fn(fn_arg);
        else if (until) sem_wait_until(&timer_wake, until);
        else sem_wait(&timer_wake);
    }
}

void ktimer_init(void)
{
    static bool started;
    if (started) return;
    started = true;
    sem_init(&timer_wake, 0);
    task_mark_essential(task_create("timer", timer_task, NULL, 4096, PRIO_MAX, NULL));
}
