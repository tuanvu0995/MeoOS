/* Programming the input path of an HDA codec: see hda_in.h (no kernel dependency). */
#include "hda_in.h"
#include "hda_verbs.h"
#include <string.h>

int hda_in_plan(const struct hda_codec *c, struct hda_in *in)
{
    static const enum hda_role roles[] = { HDA_ROLE_MIC, HDA_ROLE_LINE_IN };
    memset(in, 0, sizeof(*in));
    for (unsigned i = 0; i < sizeof(roles) / sizeof(roles[0]); i++) {
        if (hda_find_path(c, roles[i], &in->path)) continue;
        in->role = roles[i];
        unsigned pin = in->path.nid[in->path.n - 1];
        const struct hda_widget *w = hda_widget(c, pin);
        /* the CS4208 says "mono" for pin 18, which delivers both channels */
        in->mono = w && !(w->caps & HDA_WCAP_STEREO) && !(c->vendor == CS4208 && pin == 0x18);
        return 0;
    }
    return HDA_E_NO_PATH;
}

/* The amplifiers along the path: on the converter, mixers and selectors the input amplifier of the connection
 * used and any output amplifier; on the pin its input amplifier (a microphone's boost) */
static void set_amps(const struct hda_codec *c, const struct hda_path *p, bool mute, struct hda_sink *s)
{
    for (unsigned i = 0; i < p->n; i++) {
        const struct hda_widget *w = hda_widget(c, p->nid[i]);
        if (!w) continue;
        bool pin = w->type == HDA_PIN;
        if ((w->caps & HDA_WCAP_IN_AMP) && (pin || i + 1 < p->n)) {
            unsigned index = pin || w->type == HDA_SELECTOR ? 0 : p->sel[i];
            unsigned step = hda_cs4208_mic_pin(c, w->nid) ? CS4208_PIN_0DB : hda_amp_step(w->amp_in);
            hda_send(s, w->nid, HDA_VERB_SET_AMP,
                     HDA_AMP_INPUT | HDA_AMP_BOTH | HDA_AMP_INDEX(index) | (mute ? HDA_AMP_MUTE : step));
        }
        if ((w->caps & HDA_WCAP_OUT_AMP) && !pin && i)
            hda_send(s, w->nid, HDA_VERB_SET_AMP,
                     HDA_AMP_OUTPUT | HDA_AMP_BOTH | (mute ? HDA_AMP_MUTE : hda_amp_step(w->amp_out)));
    }
}

/* The pin's input driver. A microphone that is not digital needs a bias voltage: 80 % of the supply where the
 * pin offers it, else 50 %. */
static unsigned pin_in(const struct hda_widget *pin, enum hda_role role)
{
    unsigned ctl = HDA_PINCTL_IN;
    if (role != HDA_ROLE_MIC) return ctl;
    if (pin->pin_caps & HDA_PINCAP_VREF80) ctl |= HDA_PINCTL_VREF80;
    else if (pin->pin_caps & HDA_PINCAP_VREF50) ctl |= HDA_PINCTL_VREF50;
    return ctl;
}

int hda_in_setup(const struct hda_codec *c, const struct hda_in *in, unsigned tag, hda_cmd_fn cmd, void *ctx)
{
    struct hda_sink s = { cmd, ctx, 0 };
    const struct hda_path *p = &in->path;
    hda_send(&s, c->afg, HDA_VERB_SET_POWER, 0);
    if (c->vendor == CS4208) hda_cs4208_coefs(&s);     /* not its GPIO: the speakers may be playing */
    for (unsigned i = 0; i < p->n; i++) {
        const struct hda_widget *w = hda_widget(c, p->nid[i]);
        if (w && (w->caps & HDA_WCAP_POWER)) hda_send(&s, w->nid, HDA_VERB_SET_POWER, 0);
    }
    for (unsigned i = 0; i + 1 < p->n; i++) {
        const struct hda_widget *w = hda_widget(c, p->nid[i]);
        if (!w) continue;
        if (w->type != HDA_MIXER) {             /* the converter or a selector takes one of its connections */
            if (w->nconn > 1) hda_send(&s, w->nid, HDA_VERB_SET_CONN_SEL, p->sel[i]);
        } else if (w->caps & HDA_WCAP_IN_AMP) { /* a mixer adds them all: the others stay silent */
            for (unsigned k = 0; k < w->nconn; k++)
                if (k != p->sel[i])
                    hda_send(&s, w->nid, HDA_VERB_SET_AMP, HDA_AMP_INPUT | HDA_AMP_BOTH | HDA_AMP_INDEX(k) | HDA_AMP_MUTE);
        }
    }
    const struct hda_widget *pin = hda_widget(c, p->nid[p->n - 1]);
    hda_send(&s, pin->nid, HDA_VERB_SET_PIN_CTL, pin_in(pin, in->role));
    set_amps(c, p, false, &s);
    hda_send(&s, p->nid[0], HDA_VERB_SET_FORMAT, HDA_FORMAT_48K_16_2);
    hda_send(&s, p->nid[0], HDA_VERB_SET_STREAM, tag << 4);
    return s.err;
}

int hda_in_off(const struct hda_codec *c, const struct hda_in *in, hda_cmd_fn cmd, void *ctx)
{
    struct hda_sink s = { cmd, ctx, 0 };
    set_amps(c, &in->path, true, &s);
    hda_send(&s, in->path.nid[in->path.n - 1], HDA_VERB_SET_PIN_CTL, 0);
    hda_send(&s, in->path.nid[0], HDA_VERB_SET_STREAM, 0);
    return s.err;
}
