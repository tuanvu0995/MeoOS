/* The input layer: one ring of events for every keyboard and pointer, whatever driver it has (vinput.h).
 *
 * A device throws events away when its buffers are all in use, so events must not wait in the device for a
 * reader that is busy drawing. A driver whose device has an interrupt moves the events into the ring from its
 * handler (inputring.h: pointer positions take no room, releases have reserved room), and the function given to
 * vinput_set_notify() is called; the consumer (the display server) reads the ring with vinput_poll() and may
 * sleep until notified if vinput_irq_driven(). A device without an interrupt is emptied into the ring by
 * vinput_poll() itself, as often as the consumer calls it.
 *
 * The drivers: virtio-input (drivers/vinput.c, started here as a DRIVER_INPUT driver), USB keyboards and mice and
 * Bluetooth ones (drivers/hidinput.c, through vinput_put()). */
#include "kernel.h"
#include "driver.h"
#include "vinput.h"
#include "hidinput.h"
#include "inputring.h"
#include "usb/usb.h"

#define SOURCES 8
#define WAIT_MS 20000                           /* more than one driver module may take to start (kernel/module.c) */

static struct input_source sources[SOURCES];
static int nsrc, nirq;                          /* nsrc grows with interrupts masked and never shrinks */
static bool started, complete;
static void (*volatile notify)(void);

/* The ring and the counters are shared by all input devices and are touched from interrupt handlers and
 * from the reader: every access is made with interrupts masked (a source's drain function is called that way). Nothing here
 * sleeps, allocates or takes a lock. */
static struct inring ring;
static struct vinput_stats stats;
static bool loss_logged;
static void (*grab)(uint16_t code);             /* vinput_grab() */
static uint32_t down[768 / 32];                 /* keyboard keys that are down, by evdev code */

/* One event from a device into the ring, or to whoever holds the grab. Interrupts masked. */
void input_event(const struct vinput_event *in)
{
    struct vinput_event stamped = *in;
    stamped.us = platform_time_us();
    const struct vinput_event *e = &stamped;
    if (e->type == 1 /* EV_KEY */ && e->kind == 1 && e->code < 768) {
        if (e->value) down[e->code / 32] |= 1u << e->code % 32;
        else down[e->code / 32] &= ~(1u << e->code % 32);
    }
    if (grab && e->type == 1 /* EV_KEY */ && e->value == 1) {
        if (e->kind == 1) grab(e->code);
        return;
    }
    inring_put(&ring, e);
}

static void drain_all(void)
{
    for (int k = 0; k < nsrc; k++) sources[k].drain(sources[k].arg);
}

int input_add(const struct input_source *s)
{
    irq_state_t f = arch_irq_save();
    int id = nsrc < SOURCES ? nsrc : -1;
    if (id >= 0) {
        sources[id] = *s;
        nirq += s->irq;
        nsrc++;
    }
    arch_irq_restore(f);
    return id;
}

void input_moved(int id, unsigned moved)
{
    const struct input_source *s = &sources[id];
    unsigned kd = s->kind == 2;
    stats.events[kd] += moved;
    if (moved > stats.max_backlog[kd]) stats.max_backlog[kd] = moved;
    if (moved >= s->buffers) stats.starved[kd]++;   /* every buffer was in use: the device may have dropped events */
}

void input_interrupt(int id)
{
    void (*fn)(void) = notify;
    stats.irqs++;
    sources[id].drain(sources[id].arg);
    if (fn) fn();
}

void vinput_put(const struct vinput_event *ev)
{
    irq_state_t f = arch_irq_save();
    void (*fn)(void) = notify;
    input_event(ev);
    if (fn && ev->type != 3) fn();          /* not for each axis of a position: its EV_SYN follows */
    arch_irq_restore(f);
}

void vinput_stats(struct vinput_stats *out)
{
    irq_state_t f = arch_irq_save();
    *out = stats;
    out->buffers = nsrc ? sources[0].buffers : 0;
    out->ring_max_depth = ring.max_depth;
    out->merged_moves = ring.merged_moves;
    out->dropped_presses = ring.dropped_presses;
    out->lost_releases = ring.lost_releases;
    out->late_positions = ring.late_positions;
    arch_irq_restore(f);
}

void vinput_pump(void)
{
    irq_state_t f = arch_irq_save();
    drain_all();
    arch_irq_restore(f);
}

void vinput_grab(void (*fn)(uint16_t code))
{
    irq_state_t f = arch_irq_save();
    drain_all();
    grab = fn;
    arch_irq_restore(f);
}

bool vinput_key_down(void)
{
    for (unsigned i = 0; i < 768 / 32; i++)
        if (down[i]) return true;
    return false;
}

unsigned vinput_keyboards(void)
{
    unsigned n = hidinput_keyboards();
    irq_state_t f = arch_irq_save();
    for (int k = 0; k < nsrc; k++) n += sources[k].kind == 1;
    arch_irq_restore(f);
    return n;
}

void vinput_set_notify(void (*fn)(void)) { notify = fn; }

/* Also with no device: USB input calls the reader */
bool vinput_irq_driven(void)
{
    irq_state_t f = arch_irq_save();
    bool all = nirq == nsrc;
    arch_irq_restore(f);
    return all;
}

int vinput_init(void)
{
    if (!__atomic_exchange_n(&started, true, __ATOMIC_ACQ_REL)) {
        drivers_start_all(DRIVER_INPUT);
        usb_init();                 /* USB keyboards and mice deliver through vinput_put() (drivers/usb/usb_hid.c) */
        __atomic_store_n(&complete, true, __ATOMIC_RELEASE);
    }
    /* another task is at it: the caller wants all sources. A driver that ended that task must not hold the caller. */
    for (int i = 0; i < WAIT_MS / 20 && !__atomic_load_n(&complete, __ATOMIC_ACQUIRE); i++) task_sleep(20);
    irq_state_t f = arch_irq_save();
    int n = nsrc;
    arch_irq_restore(f);
    return n;
}

bool vinput_poll(struct vinput_event *ev)
{
    irq_state_t f = arch_irq_save();
    drain_all();                    /* the whole job for a polled device, a safety net otherwise */
    bool got = inring_get(&ring, ev);
    bool lost = !loss_logged && (ring.lost_releases || ring.dropped_presses);
    if (lost) loss_logged = true;
    arch_irq_restore(f);
    if (lost) kprintf("[input] more than %d key and button events were waiting to be read: some were lost (see inputstat)\n", INRING_SIZE - INRING_RESERVE);
    return got;
}
