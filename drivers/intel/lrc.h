/* What the Gen12 command streamer reads to run a submission: the register state of a context image, the commands
 * of one request in its ring, and the descriptor that names the context to the execlist port. Words in memory
 * only: nothing here touches a register, and no engine back end uses it yet (docs/graphics/intel-render-design.md,
 * "Context image and ring"). Addresses of the image, the ring and the status page are global GTT addresses,
 * which the back end has to map. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define LRC_STATE_OFFSET    4096u       /* of the register state in the image; the status page is before it */
#define LRC_STATE_WORDS     192u        /* the part of the state page this writes */
#define LRC_REQUEST_WORDS   512u         /* of one request in the ring; a power of two, it divides the ring */

enum lrc_engine { LRC_RENDER, LRC_COPY };

/* Words of the register state at which i915 names them (gt/intel_lrc_reg.h) */
#define CTX_CONTEXT_CONTROL     0x03
#define CTX_RING_HEAD           0x05
#define CTX_RING_TAIL           0x07
#define CTX_RING_START          0x09
#define CTX_RING_CTL            0x0b
#define CTX_PDP0_UDW            0x31
#define CTX_PDP0_LDW            0x33
#define CTX_R_PWR_CLK_STATE     0x43    /* render only */
#define CTX_MI_MODE             0x60

/* The state of a context that has never run. 'ring_size' is a power of two of at least a page. 'from_default': 'state'
 * is a copy of the image an engine saved, all of which it is to restore; else 'state' is zeroed, LRC_STATE_WORDS or
 * more, and nothing of an engine's context is restored. */
void lrc_state_init(uint32_t *state, enum lrc_engine engine, uint32_t ring_gtt, uint32_t ring_size, uint64_t pml4,
                    bool from_default);

/* The dword of the register state at which an image that restores nothing is ended */
uint32_t lrc_end_place(enum lrc_engine engine);
/* MI_BATCH_BUFFER_END, with or without bit 0 */
bool lrc_is_end(uint32_t v);
/* Ends 'state' at the place: a context from a default image then restores only the registers before it */
void lrc_state_end(uint32_t *state, enum lrc_engine engine);
/* May 'v' be the first dword of a command: MI, blitter or 3D. The other types are reserved. */
bool lrc_is_command(uint32_t v);

/* Where the image holds the register at 'reg' (its absolute offset), or NULL */
uint32_t *lrc_state_value(uint32_t *state, uint32_t words, uint32_t reg);

/* For an image the engine has saved its state into: have it restored the next time */
void lrc_state_resume(uint32_t *state);

/* The 64-bit descriptor of the context whose image is at 'image_gtt' (a page). 'id' (1 to 2047) tells the contexts
 * the engine has apart. */
uint64_t lrc_descriptor(uint32_t image_gtt, uint32_t id, enum lrc_engine engine);

/* A register and what the ring loads into it (a masked one's mask is part of the value) */
struct lrc_load { uint32_t reg, value; };

/* One request: forget cached translations and the aux table's, in the context's first one ('first') set up its
 * workarounds (gt.h), load the 'n' registers of 'load' (at most 128: one command), run the
 * batch at 'batch' (0: none), flush, write 'seqno' to 'seqno_gtt' (8 byte aligned, bit 5 clear) and interrupt. Before the loads, the 'nsave' registers of 'save' are stored to the words from 'save_gtt' on.
 * Writes at most LRC_REQUEST_WORDS words, an even number; how many. */
uint32_t lrc_request(uint32_t *ring, enum lrc_engine engine, uint64_t batch, uint32_t seqno_gtt, uint32_t seqno,
                     bool first, const struct lrc_load *load, uint32_t n, const uint32_t *save, uint32_t nsave,
                     uint32_t save_gtt);
