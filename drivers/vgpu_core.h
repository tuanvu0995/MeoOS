/* The part of the virtio-gpu driver that its files share: the control queue (vgpu_queue.c), used by the 3D calls
 * (vgpu.c, vgpu.h) and the display backend (vgpu_display.c). One device, one control queue with several
 * commands in flight, each built in a slot of its own. Only drivers include this. */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "virtio.h"
#include "vgpu.h"

#define VGPU_PAGE   4096u               /* one request and one response page per command in flight */

/* The header of every command and response (virtio 1.2, section 5.7.6.7) */
struct vgpu_hdr { uint32_t type, flags; uint64_t fence_id; uint32_t ctx_id; uint8_t ring_idx, pad[3]; };

#define VGPU_RESP_OK_NODATA  0x1100
#define VGPU_CMD_SUBMIT_3D   0x0207     /* the one command that is fenced (see vgpu_queue.c) */
#define VGPU_FLAG_FENCE      1u         /* the queue fills in fence_id when it sends the command */

/* Find and start the device, once; later calls return what the first one found. Called by the display server
 * only, through vgpu_display_open(). */
bool vgpu_probe(void);
struct virtq *vgpu_cursor_queue(void);  /* queue 1, without completion interrupts; NULL: none */
uint32_t vgpu_new_resource_id(void);    /* never 0 */
/* A frame is on the screen: from here on a silent device is waited for, not given up */
void vgpu_wait_forever(void);

/* ---- the screen (vgpu_display.c), for the self test ---- */
uint32_t vgpu_display_bytes(void);      /* of a full-screen image; 0: the screen is not on this device */
/* Show 'buffer' without a copy and read the screen's resource back into 'back' (both of that size, physically
 * contiguous): 0 when it holds the buffer's pixels and the screen is as before. */
int vgpu_display_selftest(uint32_t *buffer, uint32_t *back);

/* ---- the control queue (vgpu_queue.c) ---- */
bool vgpu_queue_init(struct virtio_dev *dev);       /* once, before the calls below; false: no memory or queue */
void vgpu_queue_set_irq(bool irq);                  /* false (the start): completions are polled for */
bool vgpu_queue_dead(void);                         /* the device was given up */

/* Claim a slot and start a request of 'size' bytes (at most VGPU_PAGE), zeroed, header filled in. Waits while
 * all slots are taken. The caller cannot be ended until vgpu_cmd_end(), vgpu_cmd_finish() or vgpu_cmd_send().
 * A caller that gets no slot (the device was given up, or is stuck while the caller is being ended) gets a
 * spare page: the exchange then returns -1. The pointer returned names the command in the calls below. */
void *vgpu_cmd_begin(uint32_t type, uint32_t ctx, uint32_t size);
/* Send 'len' bytes of the request and wait: 0 if the response has type 'want' (and the fence, when the request
 * set VGPU_FLAG_FENCE), -2 if not, -1 without an answer. vgpu_cmd_end() is still due. */
int vgpu_cmd_exchange(void *req, uint32_t len, uint32_t want);
const void *vgpu_cmd_response(const void *req);     /* valid until vgpu_cmd_end() */
uint32_t vgpu_cmd_response_len(const void *req);    /* bytes of it the device wrote */
void vgpu_cmd_end(void *req);
/* Exchange a command whose response carries nothing, and give the slot back */
int vgpu_cmd_finish(void *req, uint32_t len);
/* Send without waiting and give the slot up: 'done' is called once with the outcome (see vgpu_done_fn).
 * -1: not sent, and 'done' is not called. */
int vgpu_cmd_send(void *req, uint32_t len, vgpu_done_fn done, void *arg);
