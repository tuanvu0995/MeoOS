/* Sound out of a display codec (HDMI, DisplayPort): the verbs that send the output stream to a monitor. No kernel
 * dependency, like hda_codec.h: the caller supplies the verbs and the graphics driver's functions, so
 * tests/host/test_hda.c checks every verb against a made-up codec.
 *
 * The monitor plays the same stream as the analog jacks: nothing here touches the analog codec, so a failure leaves
 * the jacks as they are (which output is in use is the caller's choice, hda_stream.c). Only verbs of the HDA specification are sent, with one
 * exception: Intel's display codec 8086:2816 shows one pin and one converter until its vendor verb makes all of
 * them visible.
 * See docs/system/audio-design.md, "HDMI and DisplayPort". */
#pragma once
#include "hda_codec.h"
#include "igd_audio.h"

#define HDA_ELD_MAX     128         /* bytes of a monitor's ELD that are read */

struct hda_hdmi_gpu {
    int  (*info)(struct igd_audio_info *out);
    int  (*enable)(uint32_t rate_hz);
    void (*disable)(void);
    void (*sleep_ms)(unsigned ms);
};

struct hda_hdmi {
    bool on;                        /* the codec is set up and the graphics unit's sound is on */
    int  gpu_err;                   /* what the graphics driver refused with at the last start, else 0 */
    struct hda_path path;           /* pin, then converter */
    struct hda_codec codec;         /* the display codec as read at the last start */
};

/* True if the ELD lists 16-bit PCM, two channels, 48 kHz. */
bool hda_eld_takes_pcm(const uint8_t *eld, unsigned len);
/* Where the graphics driver reports a monitor: turn its sound on, then set up the codec on stream 'tag' in the
 * system format. 'c' is the codec as read at boot. It is moved to D0 and read again, after the vendor verb where
 * it needs one. There the pin is the one of the port the graphics driver names; other codecs take the first pin
 * with a monitor. 0: h->on. Otherwise nothing stays on: HDA_E_NO_PATH (no monitor, or no pin that leads to one
 * that plays PCM) or HDA_E_IO (a verb was not answered). Without a graphics driver no verb is sent. */
int  hda_hdmi_start(struct hda_hdmi *h, const struct hda_codec *c, const struct hda_hdmi_gpu *gpu, unsigned tag,
                    hda_cmd_fn cmd, void *ctx);
/* Undo it: the codec's stream first, then the graphics unit's sound. Does nothing unless h->on. */
void hda_hdmi_stop(struct hda_hdmi *h, const struct hda_hdmi_gpu *gpu, hda_cmd_fn cmd, void *ctx);
