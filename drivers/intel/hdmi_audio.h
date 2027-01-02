/* HDMI sound on the Intel GPU: the graphics side. The display audio unit lets the samples of the HD Audio
 * controller's display codec into the picture signal of a port the firmware already lit. No mode set, and no
 * clock, voltage, power well or port mode is changed. The codec and the controller belong to the sound driver
 * (include/igd_audio.h). This core reaches the machine only through struct iaudio_host, so tests/host/hdmi_audio_test.c
 * runs it against a mock; hdmi_audio_c3os.c is the glue. docs/graphics/intel-gpu-design.md, "HDMI sound".
 *
 * Sound has been heard from a monitor on an i5-11400 with a development build. */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "igd_audio.h"

struct iaudio_host {
    uint32_t (*rd)(uint32_t reg);
    void     (*wr)(uint32_t reg, uint32_t v);   /* called by hdmi_audio.c's filtered write only */
    void     (*delay_us)(uint32_t us);
    void     (*sleep_ms)(uint32_t ms);
    uint32_t (*time_ms)(void);
};

/* A monitor is read once and remembered until the hot-plug pin says something changed. One that does not answer may
 * still be waking: it is asked again at the times of IAUDIO_RETRIES_MS, each counted from the try before, which spans
 * the first minute after a boot or a plug-in, and then no more. A try is made only when somebody asks. */
#define IAUDIO_RETRIES_MS   { 2000u, 3000u, 5000u, 10000u, 20000u, 20000u }
#define IAUDIO_TRIES        7                   /* the first read and those */
#define IAUDIO_SPIN_POLLS   100                 /* of a wait for the DDC bus, before the task sleeps between looks */
#define IAUDIO_EDID_MS      200u                /* the longest one reading of a monitor may take, all told */

struct iaudio {
    struct iaudio_host host;
    bool on;                                    /* enabled by us: the values below are to be put back */
    int t;                                      /* the transcoder sound is on for */
    uint32_t old_freq, old_pin_buf, old_vld, old_config, old_m_cts;
    unsigned cycles;                            /* completed enable and disable pairs */
    unsigned refused;                           /* writes the filter turned down: a bug */
    /* the last answer of the monitor, for the transcoder and pixel clock it was read at */
    bool cached;
    int cached_err, cached_t, cached_clock, cached_conn;
    uint32_t cached_at;
    unsigned tries;
    uint32_t deadline;                          /* of the EDID read under way */
    struct igd_audio_info info;
    const char *said;                           /* the last refusal logged: each is said once */
};

/* The callers serialise all of these, except iaudio_halt(). */

/* Can sound be turned on for what is on the screen? Reads registers only; says in the log why not, once. */
int  iaudio_check(struct iaudio *a);
/* Is a monitor on DDI B? Two register reads. 1: yes. 0: no. -C3_EIO: the hardware does not say. */
int  iaudio_connected(struct iaudio *a);
/* The three functions of include/igd_audio.h, on one device */
int  iaudio_info(struct iaudio *a, struct igd_audio_info *out);
int  iaudio_enable(struct iaudio *a, uint32_t rate_hz);
void iaudio_disable(struct iaudio *a);
/* iaudio_disable() for the way down: takes no lock and does not sleep */
void iaudio_halt(struct iaudio *a);
/* Log every register this code looks at. Reads only. */
void iaudio_dump(struct iaudio *a);
