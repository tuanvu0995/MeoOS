/* The GPU desktop at boot: what to do next, apart from doing it (kernel/gpudesktop.c, docs/graphics/gpu-compositor.md,
 * "At boot"). The rules use no kernel call, so that tests/host/gpu_desktop_test.c runs them. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "compose_gate.h"

#define GD_GOOD_MS      60000u      /* this long of good frames clears the crash mark */
#define GD_AWAY_MS      10000u      /* a composer that does not draw for this long is gone for good or stuck */
#define GD_RETRY_MS     30000u      /* and is started once more after this long */
#define GD_WAIT_MS      5000u       /* between looks for a composer that is not there yet */

/* What the service knows of the composer's package (include/compose_gate.h) */
struct gd_package {
    bool installed, vendor;         /* meo-vulkan is there; a vendor key of this system signed it */
    bool roots_file;                /* libexec/composer is a file of root's, as every folder above it */
    uint32_t vcode;
};

/* May that package's composer be started? NULL: yes; else why not, for the log. */
static inline const char *gd_package_refusal(const struct gd_package *p)
{
    if (!p->installed) return "the package meo-vulkan is not installed";
    if (!p->vendor) return "meo-vulkan is not signed by the system's vendor";
    if (p->vcode < COMPOSER_MIN_VCODE) return "meo-vulkan is too old: 1.1.0 or later is needed";
    if (p->vcode >= COMPOSER_END_VCODE) return "meo-vulkan is too new for this system";
    if (!p->roots_file) return "the composer of meo-vulkan is missing, or others than root may change it";
    return (const char *)0;
}

/* Where the GPU desktop stands, for programs: /proc/gpudesktop (docs/graphics/gpu-compositor.md, "At boot"). Software's
 * Drivers tab reads the words; readers ignore lines and words they do not know. */
enum gd_phase {
    GD_PHASE_NONE,      /* the screen is not known yet, and for good when no GPU driver has it */
    GD_PHASE_OFF,       /* ui.gpu_desktop is off */
    GD_PHASE_PACKAGE,   /* meo-vulkan is not installed, or too old */
    GD_PHASE_STARTING,  /* from the first access to the GPU until the composer draws, and during the one retry */
    GD_PHASE_ON,        /* the composer draws */
    GD_PHASE_BLOCKED,   /* a start failed, its mark still counts, or the installed package cannot be used */
    GD_PHASE_LOST,      /* the GPU is lost until a restart */
};

static inline const char *gd_phase_word(enum gd_phase p)
{
    static const char *const words[] = { "none", "off", "package", "starting", "on", "blocked", "lost" };
    return words[p];
}

/* The phase of a package that gd_package_refusal() refuses: is it one that an install or an update would cure? */
static inline enum gd_phase gd_package_phase(const struct gd_package *p)
{
    if (!p->installed || (p->vendor && p->vcode < COMPOSER_MIN_VCODE)) return GD_PHASE_PACKAGE;
    return GD_PHASE_BLOCKED;
}

/* Does the crash mark still hold back the composer of version 'vcode'? 'text' is the mark: a sentence, then the
 * line "meo-vulkan <version code>" of the package that was being started. A mark that names another version does
 * not count: that composer was never tried. One without the line (0.1.5 and earlier, or a composer from the disk)
 * or with a damaged one always counts. */
static inline bool gd_mark_counts(const char *text, uint32_t vcode)
{
    static const char name[] = COMPOSER_PKG " ";
    const char *s = strchr(text, '\n');
    if (!s || strncmp(++s, name, sizeof(name) - 1)) return true;
    s += sizeof(name) - 1;
    uint64_t v = 0;
    const char *digits = s;
    while (*s >= '0' && *s <= '9' && v <= UINT32_MAX) v = v * 10 + (uint64_t)(*s++ - '0');
    if (s == digits || *s != '\n' || v > UINT32_MAX) return true;
    return v == vcode;
}

/* The text of /proc/gpudesktop (kernel/gpudesktop.c) */
int gpudesktop_proc(char *b, int max);

/* May the start be tried at all? NULL: yes; else why not, for the log. */
static inline const char *gd_refusal(bool setting, bool chip, const char *composer, bool mark)
{
    if (!setting) return "ui.gpu_desktop is off";
    if (!chip) return "no Intel GPU was taken";
    if (composer) return composer;                  /* why there is none to start: gd_package_refusal() */
    if (mark) return "the last start did not get through; turn it on by hand to try again";
    return (const char *)0;
}

enum gd_action {
    GD_WAIT,            /* nothing to do */
    GD_CLEAR_MARK,      /* the start has proved itself */
    GD_RETRY,           /* end the composer, wait GD_RETRY_MS, start it once more */
    GD_STOP,            /* the CPU desktop from here on: end the composer, turn the flips off, end */
    GD_STOP_LOST,       /* as GD_STOP, but the GPU is lost: its flips are not touched either */
};

struct gd_state {
    uint32_t started, seen;     /* ms: the composer's start, and the last time it was seen drawing */
    bool cleared, retried;
};

static inline void gd_started(struct gd_state *s, uint32_t now) { s->started = s->seen = now; }

/* One look: 'alive' the composer's process, 'drawing' the kernel takes its frames, 'unsafe' the GPU's guard says
 * an engine may still use memory (igd_guard_kexec_refused()). That is so for a moment in an ordinary submission, so
 * it means a lost GPU only when no frames come either. A mark that is not cleared yet stays on every way out, so
 * that the next boot does not try again. */
static inline enum gd_action gd_step(struct gd_state *s, uint32_t now, bool alive, bool drawing, bool unsafe)
{
    if (alive && drawing) {
        s->seen = now;
        if (!s->cleared && now - s->started >= GD_GOOD_MS) { s->cleared = true; return GD_CLEAR_MARK; }
        return GD_WAIT;
    }
    if (alive && now - s->seen < GD_AWAY_MS) return GD_WAIT;
    if (unsafe) return GD_STOP_LOST;
    if (s->retried) return GD_STOP;
    s->retried = true;
    return GD_RETRY;
}
