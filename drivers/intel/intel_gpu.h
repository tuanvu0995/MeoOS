/* The parts of the Intel GPU driver as they know each other and as intel_gpu.c registers them. Which of them are in
 * the driver is the build's choice: IGD=1, IGD_RENDER=1, IGD_AUDIO=1 (soc/qemu-pc/soc.mk). */
#pragma once
#include "display.h"
#include "igd_audio.h"

const struct display *intel_igd_open(void);         /* igd_c3os.c, or igd_dump.c in a register dump build */
extern const struct display_native intel_igd_display;           /* igd_c3os.c */
extern const struct igd_audio_ops intel_audio_ops;              /* hdmi_audio_c3os.c */

#ifdef CONFIG_IGD
bool intel_igd_screen_range(int which, uint32_t *from, uint32_t *to);
#else
static inline bool intel_igd_screen_range(int which, uint32_t *from, uint32_t *to) { return false; }
#endif

/* render_c3os.c */
#ifdef CONFIG_IGD_RENDER
bool intel_render_init(void);           /* register the driver behind /dev/gpu0. False: not this GPU */
bool intel_render_shutdown(void);
void intel_render_engines_lock(void);
void intel_render_engines_unlock(void);
#else
static inline bool intel_render_shutdown(void) { return true; }
static inline void intel_render_engines_lock(void) { }
static inline void intel_render_engines_unlock(void) { }
#endif
