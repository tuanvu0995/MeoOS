/* What hda_out.c and hda_in.c share: sending a series of verbs that stops at the first one without an answer,
 * and the facts about the one codec that needs more than the specification says. No kernel dependency. */
#pragma once
#include "hda_out.h"

struct hda_sink { hda_cmd_fn cmd; void *ctx; int err; };

static inline void hda_send(struct hda_sink *s, unsigned nid, unsigned verb, unsigned payload)
{
    uint32_t resp;
    if (!s->err && s->cmd(s->ctx, nid, verb, payload, &resp) < 0) s->err = HDA_E_IO;
}

static inline uint32_t hda_ask(struct hda_sink *s, unsigned nid, unsigned verb, unsigned payload)
{
    uint32_t resp = 0;
    if (!s->err && s->cmd(s->ctx, nid, verb, payload, &resp) < 0) s->err = HDA_E_IO;
    return resp;
}

/* ---- Cirrus Logic CS4208 (MacBook Air 6, MacBook Pro 11 and 12, Mac mini 7) ----
 * The speakers' amplifier is outside the codec and is switched on by the codec's GPIO 0; the vendor widget takes
 * two processing coefficients at start; the input amplifiers of three pins do not have 0 dB where their
 * parameters say. The values are those Linux uses (sound/pci/hda/patch_cirrus.c: cs4208_coef_init_verbs,
 * cs4208_fixup_gpio0, cs4208_fix_amp_caps, cs4208_probe), restated here. */
#define CS4208              0x10134208u
#define CS4208_VENDOR_NID   0x24
#define CS4208_GPIO_SPEAKER 0x01
#define CS4208_PIN_0DB      0x02    /* input amplifier of pins 18, 1b and 1c */

static inline bool hda_cs4208_mic_pin(const struct hda_codec *c, unsigned nid)
{
    return c->vendor == CS4208 && (nid == 0x18 || nid == 0x1b || nid == 0x1c);
}

static inline void hda_cs4208_coefs(struct hda_sink *s)
{
    hda_send(s, CS4208_VENDOR_NID, HDA_VERB_SET_PROC_STATE, 1);
    hda_send(s, CS4208_VENDOR_NID, HDA_VERB_SET_COEF_INDEX, 0x33);
    hda_send(s, CS4208_VENDOR_NID, HDA_VERB_SET_PROC_COEF, 0x0001);
    hda_send(s, CS4208_VENDOR_NID, HDA_VERB_SET_COEF_INDEX, 0x34);
    hda_send(s, CS4208_VENDOR_NID, HDA_VERB_SET_PROC_COEF, 0x1C01);
}
