/* The engine back end of the render side (docs/intel-render-design.md, "Engine back end"): one batch at a time on
 * the render or the copy engine, by execlist submission, waited for by polling.
 *
 * The machine is reached through struct igd_hw and struct igd_mem only, so it runs against the mock of
 * tests/host/execlists_test.c. No register is touched before the first submission.
 *
 * On hardware: "State" in docs/intel-render-design.md. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "engine.h"
#include "render_mem.h"
#include "gt.h"
#include "ggtt.h"
#include "clock.h"

struct igd_hw {
    void *ctx;
    uint32_t (*rd)(void *ctx, uint32_t reg);            /* an offset in BAR0 */
    void (*wr)(void *ctx, uint32_t reg, uint32_t v);    /* only what execlists.c lets through */
    uint64_t (*time_us)(void *ctx);
    void (*delay_us)(void *ctx, uint32_t us);
    void (*sleep_ms)(void *ctx, uint32_t ms);
    bool (*dma_direct)(void *ctx);                      /* the GPU reaches memory at physical addresses (no VT-d) */
    bool (*powered)(void *ctx);                         /* the PCI function is in power state D0 */
    bool (*root)(void *ctx);                            /* the task that submits is root's */
    void (*lock)(void *ctx);                            /* recursive; held from submit to finish */
    void (*unlock)(void *ctx);
    /* lock() without waiting: false, and nothing is held, if another task has it. Only used with idle_timer. */
    bool (*try_lock)(void *ctx);
    void (*log)(void *ctx, const char *what, uint32_t value);
    void (*entry)(void *ctx, uint32_t index, uint64_t value);   /* log one global GTT entry */
    void (*step)(void *ctx, const char *what);          /* NULL, or called before each group of register writes */
    /* NULL, or the entries the display driver has mapped something it shows in, [from, to): range 0 its flip
     * buffers, range 1 its cursor; false: it has none such */
    bool (*screen_range)(void *ctx, int which, uint32_t *from, uint32_t *to);
    uint32_t ggtt_entries;                              /* of the table, from the chip's configuration */
    uint64_t ram_top;                                   /* no memory, stolen included, lies at or above it */
    /* NULL: the GT clock is left as it is found. Else: call igd_execlists_idle() once, in 'us' microseconds, from a
     * task. Only one call is asked for at a time. */
    void (*idle_timer)(void *ctx, uint32_t us);
};

#define EL_SCREEN_RANGES    2
#define EL_SLOTS            32                          /* contexts with an image at one time, of all files */
#define EL_LEAKY            4
#define EL_OWNER_SLOTS      8                           /* images of one program: the others keep the rest */
#define EL_IMAGE_PAGES      22                          /* status page and saved state; i915 uses 14 for render */
#define EL_SLOT_PAGES       (EL_IMAGE_PAGES + 1)        /* and the ring */
#define EL_HWSP_PAGES       2                           /* one status page per engine */
/* The part of the global GTT the engines' memory is mapped in: from 512 MB on, far above the firmware's block and
 * the 256 MB aperture the display driver allocates from. Which range is taken, and what may be in its entries, is
 * decided by choose_range() (docs/intel-render-design.md, "Where in the global GTT"). */
#define EL_GGTT_ENTRY       GGTT_RENDER_ENTRY   /* below it is the display's (ggtt.h) */
#define EL_GGTT_SEARCH_END  0x40000u                    /* a 2 MB table, the smallest taken, ends here */
#define EL_GGTT_SEARCH_STEP 0x400u
#define EL_GGTT_TOP_CLEAR   0x4000u                     /* entries at the table's end that are never taken */
#define EL_GGTT_GAP         0x4000u                     /* at least this far above the firmware's block */
#define EL_GGTT_GUARD       8u                          /* entries of our scratch page on each side */
#define EL_GGTT_PAGES       (EL_HWSP_PAGES + EL_SLOTS * EL_SLOT_PAGES)
#define EL_JOB_TIMEOUT_MS   2000                        /* then the batch counts as hung and the engine is reset */
#define EL_CLOCK_IDLE_US    100000u                     /* without a batch: the lowest clock is asked for */
#define EL_STOP_WAIT_US     500000u                     /* at shutdown: a running batch gets this long */

enum el_state {
    EL_IDLE,            /* nothing touched yet */
    EL_READY,
    EL_REFUSED,         /* the machine was not as expected: nothing runs, and nothing of ours is mapped */
    EL_LOST,            /* an engine could not be reset: it may still write memory it was given */
};

/* A slot with a NULL file is free. It may still have pages: an image that could not be unmapped when its file went
 * (no forcewake, or the guard could not be set up). Its entries keep pointing at those pages until the slot is
 * mapped again or the engines are put back. */
struct el_slot {
    const void *file;
    uint32_t context;
    uint8_t engine_class;
    uint32_t owner;                     /* the program: it has at most EL_OWNER_SLOTS images */
    bool banned;                        /* a job of it hung: its image is not to be trusted */
    bool ran;                           /* the image holds state the engine saved */
    uint32_t tail, resets;
    uint64_t pml4;                      /* the address space of its last job */
    void *page[EL_SLOT_PAGES];
};

struct igd_execlists {
    struct igd_hw hw;
    const struct igd_mem *mem;
    struct igd_engine engine;
    enum el_state state;
    /* why the last take-over was refused, NULL: it was not. It is judged anew at the next one, and logged only when
     * it changes: 'quiet' while the same verdict is being reached again. */
    const char *refusal;
    bool quiet;
    bool give_back;                                 /* put the engines back when the last file with a context goes */
    /* batches since the take-over, and where their time went: the driver's part before the port write, the GPU
     * (port write until the batch is seen done, so the polling delay is in it) and the forcewake release */
    uint32_t jobs, longest_us;
    uint64_t submit_us, gpu_us, release_us, entered, started, reported;
    bool last_ok;                                   /* the batch of the last finish() ended */
    bool probing;                                   /* the permission test may write EIR and EMR */
    /* igddeny: for batches of 'file' only, slot IGD_DENY_SLOT denies IGD_DENY_PROBE ('on'), and 'held' is how many
     * of the render engine's slots read what they should just before the last such batch was submitted; 'inferred': the last
     * test judged some answer only by inference */
    struct { const void *file; bool on; unsigned held; bool inferred; } deny;
    bool touched;                                   /* engines or global GTT written and not yet put back */
    volatile bool stopping;                         /* the machine goes down: nothing is submitted any more */
    /* what the machine held before the engines were taken over, for igd_execlists_stop() */
    struct { uint32_t mode, hws, mi_mode; } before[2];
    uint32_t before_pat[4];
    uint32_t before_gt[IGD_GT_REGS];
    uint32_t ggtt;                                  /* first entry of our range; 0: none chosen */
    void *scratch;                                  /* what every entry of the range without a page maps */
    void *hwsp[EL_HWSP_PAGES];
    uint32_t seqno;
    struct el_slot slot[EL_SLOTS];
    /* What a context starts from: the image an engine saved of one that did nothing, taken after the take-over's
     * reset, so that nobody's registers reach a new context. [0] render, [1] copy. */
    void *defaults[2][EL_IMAGE_PAGES];
    bool have_default[2];
    /* the saved image is not to be restored whole: new contexts load its first part, and only root submits. Stays
     * until the machine restarts. */
    bool short_default[2];
    bool default_logged[2];
    bool no_default;                                /* debugging: new contexts inherit the engine's registers */
    uint32_t leaky[EL_LEAKY];                       /* registers no context saves, as found at take-over */
    /* the file whose context the render engine ran last, NULL: not known; and the masked registers of
     * igd_client_regs() as found at take-over */
    const void *client;
    uint32_t client_found[IGD_CLIENT_REGS];
    /* the control registers among them that are read by the ring (IGD_REG_FOUND), once per boot: before the first
     * program. 'found_ok': the register answered, else it is left alone. */
    bool found_read, saving, found_ok[IGD_CLIENT_REGS];
    /* what igd_execlists_watch() compares with: our range of the global GTT and the recorded fault as they were at
     * its first look, and where each engine was at its last one */
    bool watched, fault_known;
    uint64_t seen_gtt[EL_GGTT_PAGES + 2 * EL_GGTT_GUARD];
    uint32_t seen_fault[3];
    uint32_t seen_at[2][3];
    uint8_t moving[2];                              /* looks in a row at which the engine had moved */
    /* The GT clock (docs/intel-render-design.md, "The GT clock"). 'on': the take-over found a usable range and the
     * requests are ours until the engines are put back. 'asked': the last one, in the units of clock.h; 0: none. */
    struct {
        bool on, armed;                             /* armed: a call of igd_execlists_idle() is on its way */
        struct igd_clock_range range;
        uint32_t asked, found_request, found_control;
        uint64_t done_us;                           /* when the last batch ended */
    } clock;
    /* the job between submit() and finish() */
    struct el_slot *running;
    struct gpu_fence *fence;
    volatile uint64_t running_pml4;
};

/* What hw.idle_timer asked for: the lowest clock if no batch has ended for EL_CLOCK_IDLE_US, else ask again. It never
 * waits for the engine lock: it runs on the task of all kernel timers, and a hung batch holds that lock for seconds. */
void igd_execlists_idle(struct igd_execlists *e);
/* The clock registers, for igdclock (clock.h); nothing but forcewake is ever written. With 'wake' the GT domain is
 * held awake for the two registers in it, after a running batch has ended; without, nothing is written and no lock
 * taken, so it can be asked while a batch runs, and those (and RC_CONTROL) read 0 whenever the GT sleeps. A GPU that is lost,
 * refused or whose forcewake is somebody else's is not woken. Of a lost GPU the request, the control and RC_CONTROL are
 * not read at all: 'lost' is set and they are 0. */
void igd_execlists_clock(struct igd_execlists *e, struct igd_clock_reading *r, bool wake);
/* For the permission test (privtest.c): a register read with forcewake held, 0xffffffff if it cannot be; a write
 * of an engine's EIR or EMR; and a word of the status page of an engine for a batch to aim at, with its address in
 * the global GTT. NULL before the engines are taken over. */
uint32_t igd_execlists_peek(struct igd_execlists *e, uint32_t reg);
void igd_execlists_poke(struct igd_execlists *e, uint32_t reg, uint32_t v);
volatile uint32_t *igd_execlists_probe_words(struct igd_execlists *e, uint8_t engine_class, uint32_t *ggtt_address);
/* For igddeny (denytest.c): from now on watch the slots for batches of 'file', and with 'on' deny it IGD_DENY_PROBE.
 * NULL ends it and puts the slot back at once. It can only take access away, and from no other file. */
void igd_execlists_deny(struct igd_execlists *e, const void *file, bool on);
/* 'e' is zeroed; 'hw' is copied, 'mem' stays in use (its page, page_free, phys and flush). */
const struct igd_engine *igd_execlists_init(struct igd_execlists *e, const struct igd_hw *hw,
                                            const struct igd_mem *mem);
/* struct igd_mem.invalidate of a machine with this back end: the engines forget the translations they cached.
 * Waits for the running job. Nothing is written unless a context that still exists has run in the address space
 * 'pml4': every request forgets the cached translations before its batch, so nothing else needs it. */
void igd_execlists_invalidate(struct igd_execlists *e, uint64_t pml4);
/* Has a context that still exists run in the address space 'pml4'? */
bool igd_execlists_cached(struct igd_execlists *e, uint64_t pml4);
/* Has 'context' (or IGD_ALL_CONTEXTS) of 'file' (NULL: of any file) an image? */
bool igd_execlists_has_image(struct igd_execlists *e, const void *file, uint32_t context);
/* Where in the global GTT the engines' memory would go, by the rule the take-over uses; e->ggtt. For the tool that
 * runs it on a dump of a real table. */
bool igd_execlists_choose(struct igd_execlists *e);
/* Put the engines back (with give_back set, the release of a whole file does this by itself): reset them, give the registers their old values and unmap the status pages. Does nothing
 * while a context has an image. The next submission takes the engines over again. */
void igd_execlists_stop(struct igd_execlists *e);
/* The last stop, before a kexec, a restart or a power-off (docs/intel-render-design.md, "Stopping for a kexec or a
 * restart"). May be called with interrupts off and the other cores parked, whatever those were doing: takes no lock,
 * does not sleep, and every wait is bounded. Refuses further submissions, gives a running batch EL_STOP_WAIT_US,
 * resets both engines, gives the registers their old values and clears the global GTT range. True: the GPU reaches
 * none of our memory. False: an engine could not be reset or an entry not cleared; nothing was freed or unmapped
 * that the GPU might still reach, and only a reset of the whole machine may follow. */
bool igd_execlists_shutdown(struct igd_execlists *e);
/* The file or context is gone and the GPU cannot be asked now: forget its images in memory only. No register is
 * touched and no page is freed. */
void igd_execlists_forget(struct igd_execlists *e, const void *file, uint32_t context);
/* True: the GPU holds no mapping of our memory (never taken over, put back, or refused and undone) */
bool igd_execlists_at_rest(const struct igd_execlists *e);
/* A lost GPU is looked at again and again: the ring of each engine is stopped once more, and what would make leaving
 * the machine up unsafe is reported. 0: nothing of it, or the GPU is not lost. */
#define EL_WATCH_RUNNING    1u      /* an engine's head moved at two looks in a row: it runs although stopped */
#define EL_WATCH_FAULT      2u      /* a fault was recorded since the first look */
#define EL_WATCH_GGTT       4u      /* an entry of our range is not what it was at the first look */
uint32_t igd_execlists_watch(struct igd_execlists *e);
/* True: a GPU that could not be reset may still use memory, so no page it was ever given may be reused. */
bool igd_execlists_lost(const struct igd_execlists *e);
