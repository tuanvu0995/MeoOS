/* The microphone of an Intel High Definition Audio codec: which pin records, through which converter, and the
 * verbs that set that up. No kernel dependency, like hda_out.h, so tests/host/test_hda.c checks every verb.
 *
 * One input, chosen at start: the built-in microphone where the codec has one, else a microphone jack, else
 * line-in. No jack detection. No amplifier is set above 0 dB. See docs/system/audio-design.md, "Intel HDA". */
#pragma once
#include "hda_codec.h"

struct hda_in {
    enum hda_role role;             /* HDA_ROLE_MIC or HDA_ROLE_LINE_IN */
    struct hda_path path;           /* from the ADC (nid[0]) to the pin (nid[n-1]) */
    bool mono;                      /* the pin delivers the left channel only */
};

/* Choose the input of a codec. Returns 0 or HDA_E_NO_PATH (nothing to record from). */
int  hda_in_plan(const struct hda_codec *c, struct hda_in *in);
/* Set the path up: power to D0, connection selects, amplifiers at 0 dB, the pin's input driver (with a
 * microphone's bias where the pin has it), the converter on stream 'tag' in the system format. Returns 0 or
 * HDA_E_IO. */
int  hda_in_setup(const struct hda_codec *c, const struct hda_in *in, unsigned tag, hda_cmd_fn cmd, void *ctx);
/* Amplifiers muted, the pin off, the converter off its stream. Returns 0 or HDA_E_IO. */
int  hda_in_off(const struct hda_codec *c, const struct hda_in *in, hda_cmd_fn cmd, void *ctx);
