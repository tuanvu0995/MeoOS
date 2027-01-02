/* What keeps sound over HDMI from hurting: when the graphics driver is asked about the monitor, and the switch
 * that stops a hang from coming back with every boot. No kernel dependency (tested by tests/host/test_hda.c).
 * See docs/system/audio-design.md, "HDMI and DisplayPort". */
#pragma once
#include <stdbool.h>
#include <stdint.h>

/* ---- the periodic look ---- */

struct hda_watch { bool looked; int connected; };

/* Given what igd_audio_connected() says now (1, 0, negative: not known): is the monitor to be read
 * (igd_audio_info)? At the first look, and when the answer changes; "not known" is no change. */
bool hda_watch_changed(struct hda_watch *w, int connected);

/* ---- the switch ---- */

#define HDA_GUARD_PROVEN_MS     5000    /* this long after the monitor's sound was turned on, it did no harm */

/* The saved setting, the marker file and the clock */
struct hda_guard_ops {
    bool (*enabled)(void);              /* the setting sound.output.hdmi */
    void (*disable)(void);              /* ... set to off, saved */
    bool (*marker_exists)(void);
    int  (*marker_write)(void);         /* 0: it is on the disk */
    void (*marker_remove)(void);
    uint32_t (*now_ms)(void);
};

struct hda_guard { bool checked, armed, proven; uint32_t armed_ms; };

/* May the graphics driver be asked at all? Ask before every call. The first time it looks for the marker of a
 * boot that did not survive: then the setting is switched off, and *tripped is true. */
bool hda_guard_allows(struct hda_guard *g, const struct hda_guard_ops *ops, bool *tripped);
/* Before sound is turned on: writes the marker, once a boot. False: it cannot be written, leave sound off. */
bool hda_guard_arm(struct hda_guard *g, const struct hda_guard_ops *ops);
/* Around a read of the monitor (igd_audio_info): the marker is on the disk while it runs, so that a hang in it
 * is found at the next boot. False: it cannot be written, do not read. */
bool hda_guard_before_read(struct hda_guard *g, const struct hda_guard_ops *ops);
void hda_guard_after_read(struct hda_guard *g, const struct hda_guard_ops *ops);
/* Every look: removes the marker once sound has run for HDA_GUARD_PROVEN_MS. */
void hda_guard_tick(struct hda_guard *g, const struct hda_guard_ops *ops);
/* Sound was turned off again, or could not be turned on, and the machine is alive: the marker goes. */
void hda_guard_done(struct hda_guard *g, const struct hda_guard_ops *ops);

/* ---- reading the monitor ---- */

/* The graphics driver asks a monitor that does not answer again after 2, 3, 5, 10, 20 and 20 s, each time it is
 * called and due: it is asked at every look for that long, and no longer */
#define HDA_READ_AGAIN_MS       70000

struct hda_reader {
    struct hda_watch watch;
    bool again;                         /* not read yet: asked at every look, the marker stays on the disk */
    uint32_t since_ms;
    bool read;                          /* the last read gave a monitor */
};

/* One look: 'connected' is igd_audio_connected() now, 'read' calls igd_audio_info() (0 or a negative errno). The
 * marker is on the disk while a read may be under way, from the first try to the last. */
void hda_reader_look(struct hda_reader *r, struct hda_guard *g, const struct hda_guard_ops *ops, int connected,
                     int (*read)(void));
/* The monitor is not to be asked any more (switched off, or the machine goes down): the marker of reads goes */
void hda_reader_stop(struct hda_reader *r, struct hda_guard *g, const struct hda_guard_ops *ops);
