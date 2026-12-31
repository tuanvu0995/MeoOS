#pragma once
#include <stdint.h>
#include <stdbool.h>
/* Linux evdev; kind 1 = keyboard, 2 = pointer. us: platform_time_us() when the device delivered it (input_event();
 * for a merged pointer move, its newest part): win_event.time_us */
struct vinput_event { uint16_t type, code; uint32_t value; uint8_t kind; uint64_t us; };
/* Start the input drivers and USB. The first call does it, a later one waits for that (at most 20 s). Returns the
 * number of devices read through a queue. */
int  vinput_init(void);
/* Call fn (in interrupt context, interrupts off: do the minimum, e.g. sem_post) whenever a device has new
 * events. NULL removes it. Events are still read with vinput_poll(). */
void vinput_set_notify(void (*fn)(void));
/* True if no input device has to be polled, so the consumer may sleep until notified: every virtio device
 * raises an interrupt, and other drivers (USB HID) notify through vinput_put(). False: keep polling. */
bool vinput_irq_driven(void);
/* The next event, from the driver's ring (inputring.h). Devices with an interrupt have their events moved
 * into the ring as they arrive, so nothing is lost while the reader is busy; devices without one are
 * emptied into it here. Task context. */
bool vinput_poll(struct vinput_event *ev);
/* For other input drivers (USB HID): hand one event (evdev form, kind 1 = keyboard, 2 = pointer) to the
 * same ring, so it gets the same treatment and order as virtio input, and wake the reader. Any context;
 * never blocks. Send pointer positions as EV_ABS followed by EV_SYN, keys and buttons as press and
 * release; the ring keeps room for releases, so the caller needs no queue of its own. */
void vinput_put(const struct vinput_event *ev);
/* Counters since boot. Per device kind (index 0 keyboard, 1 pointer): events taken from the device, the
 * most found waiting at once, and `starved`, the times every buffer of the device was found used (it had
 * nowhere to put further events and has probably thrown some away). Then the ring's own (inputring.h). */
struct vinput_stats {
    uint32_t events[2], starved[2], max_backlog[2], buffers, irqs;
    uint32_t ring_max_depth, merged_moves, dropped_presses, lost_releases, late_positions;
};
void vinput_stats(struct vinput_stats *out);

/* ---- for a question only the keyboard may answer (include/confirm.h) ----
 * While fn is set, a key or button press from a device goes to it (keyboard keys) or nowhere (buttons), never
 * into the ring; releases go their way, so no key stays down. Setting it first moves what the devices hold
 * into the ring: those presses are older than the question. NULL ends it. fn runs with interrupts off. */
void vinput_grab(void (*fn)(uint16_t code));
/* Take what devices without an interrupt have, for a caller that waits while nobody calls vinput_poll() */
void vinput_pump(void);
/* Is any key of a keyboard down? */
bool vinput_key_down(void);
/* How many keyboards are attached */
unsigned vinput_keyboards(void);

/* ---- for the driver of an input device that is read through a queue (drivers/vinput.c) ----
 * The device is a source: the layer calls drain(arg) with interrupts masked whenever it wants what the device
 * holds (before every read of the ring, and for vinput_pump() and vinput_grab()). */
struct input_source {
    void   (*drain)(void *arg);     /* hand over the waiting events with input_event(), then input_moved() */
    void    *arg;
    uint8_t  kind;                  /* 1 keyboard, 2 pointer */
    bool     irq;                   /* its interrupt handler calls input_interrupt(): nobody has to poll it */
    uint16_t buffers;               /* events the device can hold */
};
/* A source id, or -1: no room. Sources are never removed. Call before the device can interrupt. */
int  input_add(const struct input_source *s);
/* One event of a source into the ring, or to whoever holds the grab. Interrupts masked. */
void input_event(const struct vinput_event *e);
/* For the counters: a drain took `moved` (> 0) events from the source. Interrupts masked. */
void input_moved(int id, unsigned moved);
/* From the interrupt handler of a source, once the interrupt is known to be its own: drain it and wake the reader */
void input_interrupt(int id);
