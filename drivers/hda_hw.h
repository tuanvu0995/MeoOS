/* Intel High Definition Audio controller: the registers and what the parts of the driver share. Written from
 * Intel's "High Definition Audio Specification" (chapter 3, registers; chapter 4, programming).
 *
 * hda.c finds the controller and the codecs, hda_ctl.c resets the controller and moves verbs, hda_stream.c
 * plays and hda_capture.c records. hda_codec.c, hda_out.c, hda_in.c, hda_hdmi.c and hda_ring.c are the parts
 * without hardware. */
#pragma once
#include "kernel.h"
#include "pci.h"
#include "snddev.h"
#include "hda_codec.h"
#include "hda_hdmi.h"
#include "hda_guard.h"
#include "hda_in.h"
#include "hda_out.h"
#include "hda_ring.h"

/* ---- controller registers ---- */
#define HDA_GCAP        0x00        /* 16: what the controller has */
#define HDA_VMIN        0x02        /* 8 */
#define HDA_VMAJ        0x03        /* 8 */
#define HDA_GCTL        0x08        /* 32 */
#define HDA_STATESTS    0x0E        /* 16: a bit per codec that has reported; write 1 to clear */
#define HDA_INTCTL      0x20        /* 32 */
#define HDA_INTSTS      0x24        /* 32 */
#define HDA_CORBLBASE   0x40
#define HDA_CORBUBASE   0x44
#define HDA_CORBWP      0x48        /* 16 */
#define HDA_CORBRP      0x4A        /* 16 */
#define HDA_CORBCTL     0x4C        /* 8 */
#define HDA_CORBSIZE    0x4E        /* 8 */
#define HDA_RIRBLBASE   0x50
#define HDA_RIRBUBASE   0x54
#define HDA_RIRBWP      0x58        /* 16 */
#define HDA_RINTCNT     0x5A        /* 16 */
#define HDA_RIRBCTL     0x5C        /* 8 */
#define HDA_RIRBSTS     0x5D        /* 8 */
#define HDA_RIRBSIZE    0x5E        /* 8 */
#define HDA_DPLBASE     0x70        /* 32: the DMA position buffer, which is not used */
#define HDA_DPUBASE     0x74

/* ---- stream descriptors: 0x20 bytes each from 0x80, the input streams first ---- */
#define HDA_SD(n)       (0x80 + 0x20 * (n))
#define SD_CTL          0x00        /* 24: control; read and stopped by its low byte */
#define SD_STS          0x03        /* 8 */
#define SD_LPIB         0x04        /* 32: link position in the buffer */
#define SD_CBL          0x08        /* 32: length of the buffer */
#define SD_LVI          0x0C        /* 16: last valid index of the descriptor list */
#define SD_FMT          0x12        /* 16 */
#define SD_BDPL         0x18        /* 32 */
#define SD_BDPU         0x1C        /* 32 */

#define GCTL_CRST       (1u << 0)
#define INTCTL_GIE      (1u << 31)
#define INTSTS_CIS      (1u << 30)      /* INTSTS: the controller's own status (RIRB, codec wake) */
#define CORBCTL_RUN     (1u << 1)
#define CORBRP_RST      (1u << 15)
#define RIRBWP_RST      (1u << 15)
#define RIRBCTL_RINTCTL (1u << 0)
#define RIRBCTL_DMA     (1u << 1)
#define RIRBSTS_ALL     0x05
#define SDCTL_SRST      (1u << 0)
#define SDCTL_RUN       (1u << 1)
#define SDCTL_IOCE      (1u << 2)
#define SDCTL_TAG(t)    ((uint32_t)(t) << 20)   /* the stream tag */
#define SDSTS_BCIS      (1u << 2)
#define SDSTS_FIFOE     (1u << 3)
#define SDSTS_DESE      (1u << 4)
#define SDSTS_ALL       (SDSTS_BCIS | SDSTS_FIFOE | SDSTS_DESE)

#define HDA_PERIODS     32          /* periods of the cyclic buffer: 320 ms */
#define HDA_QUEUE       4           /* periods queued: 40 ms, several polls */
#define HDA_POLL_MS     5
#define HDA_PERIOD_BYTES (AUDIO_PERIOD_SAMPLES * sizeof(int16_t))
#define HDA_TAG         1           /* the stream tag of the one output stream */
#define HDA_IN_TAG      2           /* ... and of the one input stream */
#define HDA_CODECS      15          /* codec addresses 0 to 14 */

struct hda_bdl { uint64_t addr; uint32_t len, flags; };     /* a buffer descriptor; flags bit 0: interrupt */

struct hda_dev {
    const struct pci_dev *pci;
    uintptr_t regs;
    uint16_t gcap;

    /* the verb rings (hda_ctl.c) */
    uint32_t *corb;
    volatile uint32_t *rirb;        /* pairs: response, then codec address and the unsolicited bit */
    uint64_t corb_phys, rirb_phys;
    unsigned corb_n, rirb_n, corb_wp, rirb_rp;
    uint16_t dead;                  /* codecs that left a verb unanswered: no more are sent to them */

    /* the codec that plays (hda.c); cad is the context of its verbs */
    unsigned cad;
    struct hda_codec codec;
    struct hda_out out;

    /* the display codec, if one reported (hda.c), and its monitor while a stream runs (hda_stream.c) */
    bool has_display;
    unsigned display_cad;
    struct hda_codec display;
    struct hda_hdmi hdmi;
    unsigned port;                  /* the output in use (hda_stream.c), 0: none named, every jack plays */

    /* the output stream (hda_stream.c) */
    unsigned sd;                    /* number of its stream descriptor */
    struct hda_bdl *bdl;
    int16_t *buf;
    uint64_t bdl_phys, buf_phys;
    struct hda_ring ring;
    uint64_t read_us;               /* when the position was read last */
    volatile uint32_t irqs;         /* interrupts of the stream that have come */
    uint32_t fifo_errors;
    uint32_t int_on;                /* the streams whose interrupt is enabled (INTCTL bits) */

    /* the input stream (hda_capture.c), where the codec that plays has something to record from (hda.c) */
    bool has_input;
    struct hda_in in;
    unsigned in_sd;
    struct hda_bdl *in_bdl;
    int16_t *in_buf;
    uint64_t in_bdl_phys, in_buf_phys;
    struct hda_ring in_ring;
    uint64_t in_read_us;
    uint32_t in_errors;
    bool reported;                  /* the log has said whether interrupts come */
};

extern struct hda_dev hda;

static inline uint8_t  hda_r8(unsigned r)  { return *(volatile uint8_t *)(hda.regs + r); }
static inline uint16_t hda_r16(unsigned r) { return *(volatile uint16_t *)(hda.regs + r); }
static inline uint32_t hda_r32(unsigned r) { return *(volatile uint32_t *)(hda.regs + r); }
static inline void hda_w8(unsigned r, uint8_t v)   { *(volatile uint8_t *)(hda.regs + r) = v; }
static inline void hda_w16(unsigned r, uint16_t v) { *(volatile uint16_t *)(hda.regs + r) = v; }
static inline void hda_w32(unsigned r, uint32_t v) { *(volatile uint32_t *)(hda.regs + r) = v; }

/* hda_ctl.c */
/* Stop every stream, both verb rings and the interrupts, with bounded waits and without sleeping. True: all
 * have stopped. Safe with interrupts off. */
bool hda_ctl_stop(void);
/* The same, and leave the controller held in reset: before the memory it was given is used for anything else.
 * False: something did not stop. Safe with interrupts off. */
bool hda_ctl_halt(void);
/* Stop what runs and reset the controller and its link. True: it came out of reset. */
bool hda_ctl_reset(void);
/* Give the controller its verb rings and start them; bus mastering is allowed here. False: out of memory. */
bool hda_ctl_rings(void);
/* Send one verb to a codec and wait for the answer (hda_cmd_fn; ctx points to the codec's address). Task
 * context only. */
int  hda_verb(void *ctx, unsigned nid, unsigned verb, unsigned payload, uint32_t *response);

/* hda_stream.c */
bool hda_stream_reset(unsigned sd);
/* Wait for the codec's function group to report D0 */
void hda_wait_awake(void);
/* Enable or disable one stream's interrupt */
void hda_stream_irq(unsigned sd, bool on);
/* hda_capture.c: the input stream. hda_capture_alloc() leaves has_input false where there is no memory for it. */
void hda_capture_alloc(unsigned dma_flags);
int  hda_capture_start(void);
void hda_capture_stop(void);
/* One recorded period (stereo) into 'period'; 1 if there was one, else 0 */
int  hda_capture_read(int16_t *period);
/* Memory for the stream, its interrupt and the registration as the system's sound device. False: not done. */
bool hda_stream_register(void);
