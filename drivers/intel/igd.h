/* Native display driver for Intel integrated graphics, 2D only: Gen12 (Rocket Lake UHD 730/750) and Gen8
 * (Broadwell Iris 6100), one generation table per build (igd_gen.h).
 *
 * It does no mode setting: it takes over the screen the firmware (UEFI GOP) lit, on the pipe and plane the
 * firmware chose, and adds what a firmware framebuffer cannot give: tear-free page flips, a vertical blank
 * to pace frames on, and a hardware cursor. If anything is not as expected, igd_attach() refuses and the
 * system stays on the firmware framebuffer.
 *
 * The core (igd.c) reaches the machine only through struct igd_host, so it runs unchanged against the mock
 * of tests/host/igd_test.c and igd8_test.c. igd_c3os.c is the glue to the kernel and include/display.h.
 *
 * On hardware: "Status" in docs/graphics/intel-gpu-design.md. */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "display.h"
#include "igd_regs.h"
#include "ggtt.h"

/* What the core needs from the kernel; the glue (igd_c3os.c) fills it from include/pci.h and bootfb.h.
 * Pointers are CPU (virtual) addresses and the only way the core touches the device; every uint64_t named
 * *_phys is a physical address, which the core compares or writes into GTT entries and never dereferences.
 * The two differ wherever memory is not identity mapped (x86-64: BARs above 4 GB, later everything). */
struct igd_host {
    uint16_t pci_device;                /* PCI device id */
    uint16_t pci_ggc;                   /* configuration word 0x50 */
    volatile uint8_t *mmio;             /* BAR0 mapped, uncached (16 MB) */
    uint8_t *aperture;                  /* BAR2 mapped, write-combining if possible */
    uint64_t aperture_phys;             /* BAR2 physical (bus) address */
    uint64_t aperture_size;
    uint64_t boot_fb_phys;              /* physical address of the framebuffer the boot loader handed over, 0 if unknown */
    /* Zeroed, physically contiguous, page-aligned memory that stays allocated; returns its physical address
     * or 0. The driver reaches it only through the aperture. */
    uint64_t (*alloc_pages)(size_t bytes);
    uint64_t (*time_us)(void);
    uint64_t ram_top;                   /* no memory lies at or above it (ggtt.h) */
    void (*sleep_ms)(uint32_t ms);      /* may switch tasks */
    void (*delay_us)(uint32_t us);      /* busy wait: used by igd_release(), which must not switch tasks */
};

#define IGD_MAX_DAMAGE 16

enum igd_error {
    IGD_OK = 0,
    IGD_E_DEVICE = -1,          /* not a supported device */
    IGD_E_NO_PIPE = -2,         /* the firmware lit no screen on this GPU */
    IGD_E_FORMAT = -3,          /* the firmware plane is not linear XRGB8888, unrotated */
    IGD_E_LAYOUT = -4,          /* plane does not cover the pipe 1:1, or lies outside the aperture */
    IGD_E_NOT_BOOT_FB = -5,     /* the boot framebuffer is not this GPU's plane (another card owns the screen) */
};
const char *igd_strerror(int err);

/* 'drawn': the number of the present whose picture it holds, 0: unknown */
struct igd_buffer { uint32_t ggtt; uint8_t *px; uint32_t drawn; };

#define IGD_BUFFERS         3           /* the firmware's framebuffer and two of ours */
#define IGD_FLIP_TIMEOUT_US 100000      /* a flip not seen by then is lost: flips are given up */

enum igd_flip_error {
    IGD_FLIP_OK = 0,
    IGD_FLIP_E_STATE = -1,      /* the screen is given back for good, or the plane is not where it was left */
    IGD_FLIP_E_MEMORY = -2,
    IGD_FLIP_E_GGTT = -3,       /* no range of the global GTT that may be taken */
    IGD_FLIP_E_PTE = -4,        /* an entry did not read back as written */
};
const char *igd_flip_strerror(int err);

struct igd_gen;

struct igd {
    struct igd_host host;
    const struct igd_gen *gen;          /* what differs by generation (igd_gen.h) */
    int pipe;
    int width, height, pitch;
    bool fw_tiled;                      /* the firmware's plane is X tiled (Apple): our own buffers are shown linear */
    bool scaled;                        /* the firmware scales this plane to the panel (pipe scaler on) */
    uint32_t vtotal_reg;                /* the transcoder's vertical timing: (total - 1) << 16 | (visible - 1) */
    uint32_t cursor_saved;              /* what the generation's cursor_setup() changed, for cursor_release() */
    /* global GTT: one allocator for everything the driver maps (see docs/graphics/intel-gpu-design.md) */
    uint32_t ggtt_floor, ggtt_top;      /* free range, bytes; handed out from the top downwards */
    uint32_t ggtt_end;                  /* end of what both the GTT and the aperture reach */
    /* scanout: buf[0] is the firmware's framebuffer, buf[1] and buf[2] ours while flips are on */
    struct igd_buffer buf[IGD_BUFFERS];
    int front;                          /* the newest picture: on the screen, or about to be */
    volatile bool flip, flip_pending;
    volatile bool released;             /* the plane is back with the firmware for good: nothing is written any more */
    uint32_t presents;                  /* accepted presents, for mark() and the ages */
    uint32_t flip_mark;                 /* 'presents' of the pending flip */
    uint64_t flip_at;                   /* when it was asked for */
    uint32_t lost_flips;
    uint64_t ggtt_filler;               /* the page the firmware maps every unused entry to (Apple), 0: none */
    uint32_t flip_from, flip_entries;   /* our range of the global GTT, in entries; 0: none mapped */
    uint64_t scratch_phys, buffer_phys[2];      /* kept once allocated: pool pages are not given back */
    int drawing;                        /* the buffer draw_begin() gave out */
    volatile bool testing;              /* the test has the screen: everything else goes to the firmware's buffer */
    /* cursor */
    bool has_cursor, cursor_on;
    uint32_t cursor_ggtt;
    int hot_x, hot_y;
    /* interrupts */
    volatile uint32_t vblanks;
    volatile int irq_fault;             /* enum igd_irq_fault: not 0 = interrupts are off for good */
    uint32_t irq_master, irq_display;   /* what was pending when they were given up, for the log */
    uint32_t irq_frame, irq_count;      /* interrupts seen in the current frame (storm detection) */
};

enum igd_irq_fault {
    IGD_IRQ_OK = 0,
    IGD_IRQ_UNKNOWN,            /* a source nobody enabled is pending: nothing here could acknowledge it */
    IGD_IRQ_STORM,              /* more than IGD_IRQ_MAX_PER_FRAME interrupts without a new frame */
    IGD_IRQ_LOST,               /* the screen refreshes but no interrupt arrives */
};
#define IGD_IRQ_MAX_PER_FRAME 32        /* at most three events are enabled, each about once a frame */

#define IGD_F_CURSOR  2

/* Is this a Gen12 GPU the driver knows? Here and inline because the register dump (igd_dump.c) needs it too and
 * is built without any other file of the driver. Which generation drives a device: igd_gen_for() (igd_gen.h). */
/* Rocket Lake GT1 device ids (Intel's public id list; cross-checked with the i915 id table) */
#define IGD_DEVICE_IDS(X) X(0x4C80) X(0x4C8A) X(0x4C8B) X(0x4C8C) X(0x4C90) X(0x4C9A)
static inline bool igd_match(uint16_t vendor, uint16_t device)
{
#define ID(device) device,
    static const uint16_t ids[] = { IGD_DEVICE_IDS(ID) };
#undef ID
    if (vendor != IGD_PCI_VENDOR) return false;
    for (unsigned i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) if (ids[i] == device) return true;
    return false;
}

int  igd_attach(struct igd *g, const struct igd_host *host, unsigned flags);

/* Page flips, off until asked for. start() takes two buffers of the screen's size and a range of the global GTT
 * below the render side's (ggtt.h), once: they are kept until a final release. stop() leaves the newest picture
 * in the firmware's framebuffer and shows that. */
int  igd_flip_start(struct igd *g);
bool igd_flip_stop(struct igd *g);

/* For the test command: take the screen for the two buffers of the driver, while what the system presents goes on
 * into the firmware's framebuffer, unseen. 0 or enum igd_flip_error. show() flips to one of the two, live() says
 * whether it is on the screen, end() shows the firmware's framebuffer again. */
int  igd_test_begin(struct igd *g);
uint8_t *igd_test_buffer(struct igd *g, int i);
void igd_test_show(struct igd *g, int i);
bool igd_test_live(struct igd *g, int i);
bool igd_test_end(struct igd *g);

/* The newest buffer is written, without a flip: on the screen at once, or with the pending flip. The other buffers
 * are then of unknown age. */
void igd_present(struct igd *g, const void *src, int src_pitch, const struct display_rect *rects, int n);
/* Draw into the back buffer and flip (include/display.h: draw_begin(), draw_end(), try_present(), buffer_age()).
 * Without flips these are the firmware's buffer and no flip. Never sleeps: NULL or false while a flip is pending. */
uint8_t *igd_draw_begin(struct igd *g, uint32_t *age);
void igd_draw_end(struct igd *g);
bool igd_try_present(struct igd *g, const void *src, int src_pitch, const struct display_rect *rects, int n);
uint32_t igd_buffer_age(struct igd *g);

uint32_t igd_mark(const struct igd *g);
bool igd_presented(struct igd *g, uint32_t mark);
/* Has the pending flip happened (or is none pending)? One lost for IGD_FLIP_TIMEOUT_US stops the flips. */
bool igd_flip_done(struct igd *g);
/* Microseconds until the next vertical blank, by the scan line; 'frame_us' is the length of a frame */
uint32_t igd_us_to_vblank(struct igd *g, uint32_t frame_us);
uint32_t igd_frame_count(struct igd *g);        /* hardware frame counter: changes once per vertical blank */
/* The refresh rate in millihertz, timed by the frame counter over about IGD_REFRESH_MS; 0 when the host has no
 * clock, the counter does not move or the figure lies outside 24 to 360 Hz. Sleeps between the two frame
 * starts it times, and busy-waits only for those (at most two frames). */
#define IGD_REFRESH_MS  50u
uint32_t igd_refresh_mhz(struct igd *g);

bool igd_cursor_set(struct igd *g, const uint32_t *argb, int w, int h, int hot_x, int hot_y);
void igd_cursor_move(struct igd *g, int x, int y);
void igd_cursor_hide(struct igd *g);

/* The panel's backlight as the firmware left it, read by the generation (igd_gen.h). Its frequency is never changed:
 * only the duty cycle is written, and never below IGD_BRIGHTNESS_MIN percent, so the screen never goes dark. */
struct igd_backlight {
    uint32_t period, duty;              /* PWM clocks; duty as the panel sees it (polarity undone) */
    uint32_t duty_reg;                  /* the register the PWM takes its duty from */
    bool cpu;                           /* that is the CPU's register */
    bool inverted;                      /* active low */
};
#define IGD_BRIGHTNESS_MIN 5
/* Brightness in percent: set it (clamped to IGD_BRIGHTNESS_MIN..100), or only read it (percent < 0). Returns the
 * brightness now, or -1: no backlight this driver may change (the generation has none, the PWM is off, its period is
 * 0, or the screen is given back for good). The level set stays through a restart; the firmware sets its own. */
int  igd_brightness(struct igd *g, int percent);

/* Put the firmware's picture back before something else takes the screen: the cursor off, the plane on the
 * firmware's buffer. Takes no lock and does not switch tasks, so a fault handler may call it. 'final' (before a
 * kexec, a restart or a power-off): also unmap the driver's GTT entries and write nothing from then on. False:
 * the display did not confirm within 100 ms. Writes nothing when the driver runs with neither flips nor a
 * cursor. */
bool igd_release(struct igd *g, bool final);

/* Interrupts. igd_irq_quiesce() switches off every source the device has, whatever the firmware left on;
 * only then may its interrupt be routed to igd_irq(), and igd_irq_enable() called. igd_irq() acknowledges
 * and returns the events. If it cannot deassert the line by acknowledging (a source it did not enable, or a
 * storm) it quiesces the device, sets irq_fault and returns IGD_EV_IRQ_OFF. Without interrupts the glue polls
 * igd_frame_count(). */
#define IGD_EV_VBLANK     1u
#define IGD_EV_FLIP_DONE  2u
#define IGD_EV_UNDERRUN   4u
#define IGD_EV_IRQ_OFF    8u            /* interrupts were given up: poll from now on */
void     igd_irq_quiesce(struct igd *g);
void     igd_irq_give_up(struct igd *g, enum igd_irq_fault why);
void     igd_irq_enable(struct igd *g, bool on);
uint32_t igd_irq(struct igd *g);

/* Map 'bytes' of physical memory into the global GTT; returns the GTT offset or 0 (0 is never handed out) */
uint32_t igd_ggtt_map(struct igd *g, uint64_t phys, size_t bytes);
