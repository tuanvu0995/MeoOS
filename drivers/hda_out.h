/* The analog output of an Intel High Definition Audio codec: which jacks play, and the verbs that set them up.
 * No kernel dependency, like hda_codec.h, so tests/host/test_hda.c checks every verb that would be sent.
 *
 * The outputs are the line-out and the headphone jack where each has a path, and a built-in speaker where there
 * is no line-out (a laptop's). No amplifier is ever set above 0 dB.
 * See docs/system/audio-design.md, "Intel HDA". */
#pragma once
#include "hda_codec.h"

#define HDA_OUT_MAX     2           /* line-out and headphone, or headphone and speaker */

struct hda_out {
    unsigned n;
    struct { enum hda_role role; struct hda_path path; } out[HDA_OUT_MAX];
};

/* Choose the outputs of a codec. Returns 0 or HDA_E_NO_PATH (no analog output: leave the codec alone). */
int  hda_out_plan(const struct hda_codec *c, struct hda_out *o);
/* The gain step of an amplifier that is 0 dB: the offset of its parameters, never past its last step. An
 * amplifier that says nothing about itself (0) gets step 0, its lowest. */
unsigned hda_amp_step(uint32_t amp_caps);
/* Set the paths up, muted: power to D0, connection selects, every amplifier on the way muted, the pins' output
 * drivers on, the converters taking stream 'tag' in the system format. Returns 0 or HDA_E_IO. */
int  hda_out_setup(const struct hda_codec *c, const struct hda_out *o, unsigned tag, hda_cmd_fn cmd, void *ctx);
/* The outputs in 'mask' (bit i: o->out[i]) drive their pins, the others do not. After hda_out_setup(), and while
 * playing. The amplifiers, which paths share, are left as they are; an amplifier outside the codec that only the
 * speaker uses (CS4208) follows the speaker. */
int  hda_out_route(const struct hda_codec *c, const struct hda_out *o, unsigned mask, hda_cmd_fn cmd, void *ctx);
/* Is something plugged into output 'i'? True for a built-in speaker, for a jack that cannot tell and when the
 * codec does not answer: an output is left out only when it is known to be empty. */
bool hda_out_plugged(const struct hda_codec *c, const struct hda_out *o, unsigned i, hda_cmd_fn cmd, void *ctx);
/* Mute the paths' amplifiers, or set them to 0 dB. Returns 0 or HDA_E_IO. */
int  hda_out_mute(const struct hda_codec *c, const struct hda_out *o, bool mute, hda_cmd_fn cmd, void *ctx);
/* Pins back to high impedance, converters off their stream, an outside speaker amplifier off; call after
 * hda_out_mute(). */
int  hda_out_off(const struct hda_codec *c, const struct hda_out *o, hda_cmd_fn cmd, void *ctx);
