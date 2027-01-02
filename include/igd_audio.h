/* Sound over HDMI and DisplayPort: what the graphics driver does for the sound driver. The display codec of the
 * HDA controller carries samples to a port, but only the graphics unit can let them into the picture signal.
 *
 * The Intel implementation is drivers/intel/hdmi_audio_c3os.c, built with IGD_AUDIO=1 (docs/graphics/intel-gpu-design.md,
 * "HDMI sound"). It registers itself with audio/igd_audio.c; until then, and in every other build, the functions fail,
 * so the sound driver leaves the display codec as it is. Functions return 0 or a negative errno
 * (C3_E*). Task context. */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

struct igd_audio_info {
    uint8_t eld[128];               /* what the monitor says about its sound (EDID-like data) */
    uint8_t eld_len;
    uint8_t port, pipe;
    bool    hdmi;                   /* false: DisplayPort */
};

/* Is a monitor plugged in? Cheap (register reads, no DDC bus, no lock): for polling. 1: yes. 0: no. Negative: there
 * is no graphics driver or the hardware does not say. */
int  igd_audio_connected(void);
/* The monitor that can play sound now; an error if there is none. The monitor is read once and remembered. */
int  igd_audio_info(struct igd_audio_info *out);
/* Turn sound on for that monitor, at 'rate_hz' samples per second. */
int  igd_audio_enable(uint32_t rate_hz);
void igd_audio_disable(void);
/* Disable for the way down (a kexec): called with interrupts off, takes no lock and does not sleep. */
void igd_audio_halt(void);

/* ---- for the graphics driver: the five functions above ---- */
struct igd_audio_ops {
    int  (*connected)(void);
    int  (*info)(struct igd_audio_info *out);
    int  (*enable)(uint32_t rate_hz);
    void (*disable)(void);
    void (*halt)(void);
};
bool igd_audio_register(const struct igd_audio_ops *ops);       /* false: there is one already */
/* A module faulted: if the registered functions are in this memory they are not called again. Trap handler. */
void igd_audio_module_lost(const void *start, size_t size);
