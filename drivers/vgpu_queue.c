/* The control queue of virtio-gpu (vgpu_core.h): up to SLOTS commands in flight, each in a slot with its own
 * request and response page and its own two descriptors. The device answers a fenced command when its fence has
 * signalled and goes on with the commands behind it, so answers come back in any order.
 *
 * Fenced commands (3D work) may hold at most VGPU_FENCES_MAX slots. The others stay free for the screen and for
 * short commands, so GPU work that takes long cannot stop the screen.
 *
 * Locking: slot states, the ring and the fence counter are touched with interrupts masked, for a few
 * instructions; the interrupt handler takes the answers (vgpu_poll()). The two counting semaphores hand out
 * slots. A slot's pages belong to the task that claimed it until the command is sent, then to the device, then
 * to the waiting task again. A claimed slot's holder cannot be ended (task_nokill_enter).
 *
 * A slow device is waited for: the host may be busy or stopped for a while, and the screen depends on the
 * answer. A task that is being ended while the device is slow stops waiting; its command stays with the device
 * and the slot comes back with the answer. Only before the first frame is on the screen (vgpu_wait_forever())
 * is a device that stays silent given up, so that another display backend can be used; it may still write the
 * pages later, so they are never reused. */
#include "kernel.h"
#include "pci.h"
#include "virtio.h"
#include "vgpu.h"
#include "vgpu_core.h"

#define QUEUE_SIZE  32
#define SLOTS       (QUEUE_SIZE / 2)    /* commands in flight: two descriptors each */
#define SLOW_US     5000000u            /* said once in the log */
#define GIVE_UP_US  15000000u           /* only while nothing depends on the device yet */
_Static_assert(VGPU_FENCES_MAX < SLOTS, "slots are left for commands without a fence");

enum state {
    FREE,
    BUILDING,                           /* claimed, the request is being written or the answer read */
    SENT,                               /* with the device, a task waits for it */
    ASYNC,                              /* with the device, 'done' is called with the outcome */
    ORPHAN,                             /* with the device, nobody waits any more */
    ANSWERED,                           /* back, the waiting task has not read it yet */
};

struct slot {
    enum state state;
    bool fenced;                        /* counts against VGPU_FENCES_MAX */
    struct task *owner;                 /* who claimed it; NULL once it is the device's alone */
    uint8_t *req, *resp;                /* one page each */
    uint64_t req_pa, resp_pa, fence, sent_us;
    uint32_t resp_len;                  /* bytes the device wrote for the last command */
    uint32_t stale_len;                 /* bytes an earlier answer left in 'resp' */
    sem_t answered;
    vgpu_done_fn done;
    void *arg;
};

static struct {
    struct virtq vq;
    struct slot slot[SLOTS];
    sem_t free, free_fenced;            /* slots to claim; fenced commands take one of each */
    uint64_t fence;                     /* the last fence id given out: they rise in ring order */
    bool irq, patient;                  /* patient: never give up (the screen is on the device) */
    volatile bool dead;
    volatile bool slow;                 /* a command without a fence is unanswered for more than SLOW_US */
} q;

/* Takes the writes of callers that get no slot: the device is given up, or stuck and the caller is being ended */
static uint8_t spare[VGPU_PAGE];

bool vgpu_queue_init(struct virtio_dev *dev)
{
    uint64_t pa;
    uint8_t *pages = dma_alloc(SLOTS * 2 * VGPU_PAGE, VGPU_PAGE, 0, &pa);
    if (!pages || !virtio_queue(&q.vq, dev, 0, QUEUE_SIZE)) {       /* the device has not seen the pages */
        dma_free(pages);
        return false;
    }
    for (int i = 0; i < SLOTS; i++) {
        struct slot *s = &q.slot[i];
        uint32_t off = (uint32_t)i * 2 * VGPU_PAGE;
        s->req = pages + off;
        s->resp = s->req + VGPU_PAGE;
        s->req_pa = pa + off;
        s->resp_pa = s->req_pa + VGPU_PAGE;
    }
    sem_init(&q.free, SLOTS);
    sem_init(&q.free_fenced, VGPU_FENCES_MAX);
    return true;
}

void vgpu_queue_set_irq(bool irq) { q.irq = irq; }
void vgpu_wait_forever(void) { q.patient = true; }
bool vgpu_queue_dead(void) { return q.dead; }

/* NULL: 'req' is the spare page */
static struct slot *slot_of(const void *req)
{
    for (int i = 0; i < SLOTS; i++)
        if (q.slot[i].req == req) return &q.slot[i];
    return NULL;
}

/* Interrupts masked */
static void release(struct slot *s)
{
    bool fenced = s->fenced;
    s->state = FREE;
    sem_post(&q.free);
    if (fenced) sem_post(&q.free_fenced);
}

/* A device that keeps refusing must not fill the log: one line a second, with the number left out */
static void report_refusal(uint32_t cmd, uint32_t type)
{
    static uint64_t next;
    static unsigned skipped;
    uint64_t now = platform_time_us();
    if (now < next) { skipped++; return; }
    next = now + 1000000u;
    kprintf("[gpu] command 0x%x failed: 0x%x (%u more not shown before it)\n", (unsigned)cmd, (unsigned)type, skipped);
    skipped = 0;
}

/* Is the answer of s the one wanted? A fenced command's answer must also carry its fence. */
static bool answer_ok(const struct slot *s, uint32_t want)
{
    const struct vgpu_hdr *cmd = (const struct vgpu_hdr *)s->req, *h = (const struct vgpu_hdr *)s->resp;
    uint32_t type = s->resp_len >= sizeof(*h) ? h->type : 0;
    if (type != want) {
        report_refusal(cmd->type, type);
        return false;
    }
    return !(cmd->flags & VGPU_FLAG_FENCE) || ((h->flags & VGPU_FLAG_FENCE) && h->fence_id == s->fence);
}

void vgpu_poll(void)
{
    irq_state_t f = arch_irq_save();
    uint32_t id, len;
    while (!q.dead && virtq_take(&q.vq, &id, &len)) {
        struct slot *s = &q.slot[id / 2 % SLOTS];
        s->resp_len = len > VGPU_PAGE ? VGPU_PAGE : len;
        if (s->resp_len > s->stale_len) s->stale_len = s->resp_len;
        if (q.slow && !s->fenced) {
            kprintf("[gpu] the device answered\n");
            q.slow = false;
        }
        if (s->state == SENT) {
            s->state = ANSWERED;
            sem_post(&s->answered);
        } else if (s->state == ASYNC) {
            s->done(s->arg, answer_ok(s, VGPU_RESP_OK_NODATA));
            release(s);
        } else if (s->state == ORPHAN) {
            release(s);
        }
    }
    arch_irq_restore(f);
}

/* Stop using a device that never answered: whoever waits is told that it failed. The slots stay taken. */
static void give_up(void)
{
    irq_state_t f = arch_irq_save();
    if (!q.dead) {
        q.dead = true;
        for (int i = 0; i < SLOTS; i++) {
            struct slot *s = &q.slot[i];
            if (s->state == SENT) {
                s->state = ANSWERED;
                s->resp_len = 0;
                sem_post(&s->answered);
            } else if (s->state == ASYNC) {
                s->state = ORPHAN;
                s->done(s->arg, false);
            }
        }
        kprintf("[gpu] the device does not answer, not using it any more\n");
    }
    arch_irq_restore(f);
}

/* Take a slot's permit. False: the device was given up, or the caller is being ended and no slot comes free */
static bool take(sem_t *permits)
{
    uint64_t t0 = platform_time_us();
    while (!sem_wait_timeout(permits, 100)) {
        if (!q.irq) vgpu_poll();
        if (q.dead || (task_kill_pending() && (q.slow || platform_time_us() - t0 > SLOW_US))) return false;
    }
    return true;
}

/* A free slot, or NULL. The caller cannot be ended until vgpu_cmd_end(). */
static struct slot *claim(bool fenced)
{
    task_nokill_enter();                /* before the wait: a kill right after the wake would lose the permit */
    if (fenced && !take(&q.free_fenced)) return NULL;
    if (!take(&q.free)) {
        if (fenced) sem_post(&q.free_fenced);
        return NULL;
    }
    irq_state_t f = arch_irq_save();
    struct slot *s = NULL;
    for (int i = 0; i < SLOTS && !s; i++)
        if (q.slot[i].state == FREE) s = &q.slot[i];
    s->state = BUILDING;                /* a permit was taken: there is one */
    s->fenced = fenced;
    s->owner = current_task;
    s->done = NULL;
    sem_init(&s->answered, 0);
    arch_irq_restore(f);
    return s;
}

void *vgpu_cmd_begin(uint32_t type, uint32_t ctx, uint32_t size)
{
    struct slot *s = q.dead ? (task_nokill_enter(), NULL) : claim(type == VGPU_CMD_SUBMIT_3D);
    uint8_t *req = s ? s->req : spare;
    memset(req, 0, size);
    struct vgpu_hdr *h = (struct vgpu_hdr *)req;
    h->type = type;
    h->ctx_id = ctx;
    return req;
}

/* Hand the request to the device. False: it was given up. */
static bool send(struct slot *s, uint32_t len, enum state state)
{
    struct vgpu_hdr *h = (struct vgpu_hdr *)s->req;
    uint16_t head = (uint16_t)((s - q.slot) * 2);
    /* A reply shorter than the last one must not expose what that one left behind */
    memset(s->resp, 0, s->stale_len);
    s->stale_len = 0;
    irq_state_t f = arch_irq_save();
    bool ok = !q.dead;
    if (ok) {
        if (h->flags & VGPU_FLAG_FENCE) s->fence = h->fence_id = ++q.fence;
        s->state = state;
        if (state == ASYNC) s->owner = NULL;
        s->sent_us = platform_time_us();
        q.vq.desc[head] = (struct vq_desc){ s->req_pa, len, VD_NEXT, (uint16_t)(head + 1) };
        q.vq.desc[head + 1] = (struct vq_desc){ s->resp_pa, VGPU_PAGE, VD_WRITE, 0 };
        virtq_add(&q.vq, head);
        virtq_kick(&q.vq);
    }
    arch_irq_restore(f);
    return ok;
}

/* Wait for the answer. False: none, because the device was given up or because the caller is being ended and
 * the device is stuck; the slot is then no longer the caller's. */
static bool wait_answer(struct slot *s)
{
    bool slow = false;
    for (;;) {
        vgpu_poll();                    /* also where there is no interrupt */
        if (s->state == ANSWERED) break;
        uint64_t waited = platform_time_us() - s->sent_us;
        if (!q.patient && !s->fenced && waited > GIVE_UP_US) {
            give_up();
            continue;
        }
        if (!slow && waited > SLOW_US) {
            slow = true;
            if (!s->fenced && !q.slow) {         /* a fence may take as long as the GPU's work */
                kprintf("[gpu] the device is slow to answer, waiting for it\n");
                q.slow = true;
            }
        }
        if ((slow || q.slow) && task_kill_pending()) {
            irq_state_t f = arch_irq_save();
            bool orphaned = s->state == SENT;
            if (orphaned) s->state = ORPHAN, s->owner = NULL;
            arch_irq_restore(f);
            if (orphaned) return false;
            continue;
        }
        if (q.irq) sem_wait_timeout(&s->answered, 100);
        else task_sleep(slow ? 10 : 1);
    }
    if (q.dead) return false;           /* the slot stays taken: the device may still write it */
    s->state = BUILDING;
    return true;
}

int vgpu_cmd_exchange(void *req, uint32_t len, uint32_t want)
{
    struct slot *s = slot_of(req);
    if (!s || s->state != BUILDING || !send(s, len, SENT) || !wait_answer(s)) return -1;
    return answer_ok(s, want) ? 0 : -2;
}

int vgpu_cmd_send(void *req, uint32_t len, vgpu_done_fn done, void *arg)
{
    struct slot *s = slot_of(req);
    int r = -1;
    if (s && s->state == BUILDING) {
        s->done = done;
        s->arg = arg;
        if (send(s, len, ASYNC)) r = 0;     /* the slot comes back with the answer */
    }
    if (r) vgpu_cmd_end(req);
    else task_nokill_leave();
    return r;
}

const void *vgpu_cmd_response(const void *req)
{
    const struct slot *s = slot_of(req);
    return s ? s->resp : spare;
}

uint32_t vgpu_cmd_response_len(const void *req)
{
    const struct slot *s = slot_of(req);
    return s ? s->resp_len : 0;
}

/* Gives the slot back if it is still the caller's: one left with the device comes back with the answer */
void vgpu_cmd_end(void *req)
{
    struct slot *s = slot_of(req);
    if (s) {
        irq_state_t f = arch_irq_save();
        if (s->state == BUILDING && s->owner == current_task) release(s);
        arch_irq_restore(f);
    }
    task_nokill_leave();
}

int vgpu_cmd_finish(void *req, uint32_t len)
{
    int r = vgpu_cmd_exchange(req, len, VGPU_RESP_OK_NODATA);
    vgpu_cmd_end(req);
    return r;
}
