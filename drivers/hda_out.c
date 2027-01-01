/* Programming the output paths of an HDA codec: see hda_out.h (no kernel dependency). */
#include "hda_out.h"
#include <stddef.h>
#include <string.h>

int hda_out_plan(const struct hda_codec *c, struct hda_out *o)
{
    static const enum hda_role roles[] = { HDA_ROLE_LINE_OUT, HDA_ROLE_HEADPHONE };
    memset(o, 0, sizeof(*o));
    for (unsigned i = 0; i < sizeof(roles) / sizeof(roles[0]); i++) {
        if (hda_find_path(c, roles[i], &o->out[o->n].path)) continue;
        o->out[o->n++].role = roles[i];
    }
    bool line_out = o->n && o->out[0].role == HDA_ROLE_LINE_OUT;
    if (!line_out && !hda_find_path(c, HDA_ROLE_SPEAKER, &o->out[o->n].path)) o->out[o->n++].role = HDA_ROLE_SPEAKER;
    return o->n ? 0 : HDA_E_NO_PATH;
}

unsigned hda_amp_step(uint32_t amp_caps)
{
    unsigned zero_db = amp_caps & 0x7F, last = (amp_caps >> 8) & 0x7F;
    return zero_db < last ? zero_db : last;
}

struct sink { hda_cmd_fn cmd; void *ctx; int err; };

static void send(struct sink *s, unsigned nid, unsigned verb, unsigned payload)
{
    uint32_t resp;
    if (!s->err && s->cmd(s->ctx, nid, verb, payload, &resp) < 0) s->err = HDA_E_IO;
}

static uint32_t ask(struct sink *s, unsigned nid, unsigned verb, unsigned payload)
{
    uint32_t resp = 0;
    if (!s->err && s->cmd(s->ctx, nid, verb, payload, &resp) < 0) s->err = HDA_E_IO;
    return resp;
}

/* The amplifiers of one path, from the pin to the converter: every output amplifier, and on a mixer or selector
 * the input amplifier of the connection the path uses */
static void set_amps(const struct hda_codec *c, const struct hda_path *p, bool mute, struct sink *s)
{
    for (unsigned i = 0; i < p->n; i++) {
        const struct hda_widget *w = hda_widget(c, p->nid[i]);
        if (!w) continue;
        if (w->caps & HDA_WCAP_OUT_AMP)
            send(s, w->nid, HDA_VERB_SET_AMP,
                 HDA_AMP_OUTPUT | HDA_AMP_BOTH | (mute ? HDA_AMP_MUTE : hda_amp_step(w->amp_out)));
        if ((w->caps & HDA_WCAP_IN_AMP) && (w->type == HDA_MIXER || w->type == HDA_SELECTOR) && i + 1 < p->n)
            send(s, w->nid, HDA_VERB_SET_AMP,
                 HDA_AMP_INPUT | HDA_AMP_BOTH | HDA_AMP_INDEX(w->type == HDA_MIXER ? p->sel[i] : 0)
                 | (mute ? HDA_AMP_MUTE : hda_amp_step(w->amp_in)));
    }
}

/* ---- Cirrus Logic CS4208 (MacBook Air 6, MacBook Pro 11 and 12, Mac mini 7) ----
 * The speakers' amplifier is outside the codec and is switched on by the codec's GPIO 0; the vendor widget takes
 * two processing coefficients at start. The values are those Linux uses (sound/pci/hda/patch_cirrus.c:
 * cs4208_coef_init_verbs, cs4208_fixup_gpio0, cs_init, cs_automute), restated here. */
#define CS4208              0x10134208u
#define CS4208_VENDOR_NID   0x24
#define CS4208_GPIO_SPEAKER 0x01

static void cs4208_setup(const struct hda_codec *c, struct sink *s)
{
    send(s, CS4208_VENDOR_NID, HDA_VERB_SET_PROC_STATE, 1);
    send(s, CS4208_VENDOR_NID, HDA_VERB_SET_COEF_INDEX, 0x33);
    send(s, CS4208_VENDOR_NID, HDA_VERB_SET_PROC_COEF, 0x0001);
    send(s, CS4208_VENDOR_NID, HDA_VERB_SET_COEF_INDEX, 0x34);
    send(s, CS4208_VENDOR_NID, HDA_VERB_SET_PROC_COEF, 0x1C01);
    send(s, c->afg, HDA_VERB_SET_GPIO_MASK, CS4208_GPIO_SPEAKER);
    send(s, c->afg, HDA_VERB_SET_GPIO_DIR, CS4208_GPIO_SPEAKER);
    send(s, c->afg, HDA_VERB_SET_GPIO_DATA, 0);         /* the amplifier stays off until the speaker plays */
}

/* The speakers' amplifier on while the speaker pin drives, off otherwise */
static void speaker_amp(const struct hda_codec *c, bool on, struct sink *s)
{
    if (c->vendor == CS4208) send(s, c->afg, HDA_VERB_SET_GPIO_DATA, on ? CS4208_GPIO_SPEAKER : 0);
}

static unsigned pin_on(const struct hda_widget *pin, enum hda_role role)
{
    bool phones = role == HDA_ROLE_HEADPHONE && (pin->pin_caps & HDA_PINCAP_HEADPHONE);
    return HDA_PINCTL_OUT | (phones ? HDA_PINCTL_HEADPHONE : 0);
}

static void setup_path(const struct hda_codec *c, enum hda_role role, const struct hda_path *p, unsigned tag,
                       struct sink *s)
{
    for (unsigned i = 0; i < p->n; i++) {
        const struct hda_widget *w = hda_widget(c, p->nid[i]);
        if (w && (w->caps & HDA_WCAP_POWER)) send(s, w->nid, HDA_VERB_SET_POWER, 0);
    }
    set_amps(c, p, true, s);
    for (unsigned i = 0; i + 1 < p->n; i++) {
        const struct hda_widget *w = hda_widget(c, p->nid[i]);
        if (!w) continue;
        if (w->type != HDA_MIXER) {             /* a pin or selector takes one of its connections */
            if (w->nconn > 1) send(s, w->nid, HDA_VERB_SET_CONN_SEL, p->sel[i]);
        } else if (w->caps & HDA_WCAP_IN_AMP) { /* a mixer adds them all: the others stay silent */
            for (unsigned k = 0; k < w->nconn; k++)
                if (k != p->sel[i])
                    send(s, w->nid, HDA_VERB_SET_AMP, HDA_AMP_INPUT | HDA_AMP_BOTH | HDA_AMP_INDEX(k) | HDA_AMP_MUTE);
        }
    }
    const struct hda_widget *pin = hda_widget(c, p->nid[0]);
    send(s, pin->nid, HDA_VERB_SET_PIN_CTL, pin_on(pin, role));
    if (pin->pin_caps & HDA_PINCAP_EAPD)        /* the other bits of the register keep their value */
        send(s, pin->nid, HDA_VERB_SET_EAPD, (ask(s, pin->nid, HDA_VERB_GET_EAPD, 0) & 7) | HDA_EAPD_ON);
    unsigned dac = p->nid[p->n - 1];
    send(s, dac, HDA_VERB_SET_FORMAT, HDA_FORMAT_48K_16_2);
    send(s, dac, HDA_VERB_SET_STREAM, tag << 4);
}

int hda_out_setup(const struct hda_codec *c, const struct hda_out *o, unsigned tag, hda_cmd_fn cmd, void *ctx)
{
    struct sink s = { cmd, ctx, 0 };
    send(&s, c->afg, HDA_VERB_SET_POWER, 0);
    if (c->vendor == CS4208) cs4208_setup(c, &s);
    for (unsigned i = 0; i < o->n; i++) setup_path(c, o->out[i].role, &o->out[i].path, tag, &s);
    return s.err;
}

int hda_out_route(const struct hda_codec *c, const struct hda_out *o, unsigned mask, hda_cmd_fn cmd, void *ctx)
{
    struct sink s = { cmd, ctx, 0 };
    bool speaker = false;
    for (unsigned i = 0; i < o->n; i++) {
        const struct hda_widget *pin = hda_widget(c, o->out[i].path.nid[0]);
        if (pin) send(&s, pin->nid, HDA_VERB_SET_PIN_CTL, mask >> i & 1 ? pin_on(pin, o->out[i].role) : 0);
        speaker |= o->out[i].role == HDA_ROLE_SPEAKER && (mask >> i & 1);
    }
    speaker_amp(c, speaker, &s);
    return s.err;
}

bool hda_out_plugged(const struct hda_codec *c, const struct hda_out *o, unsigned i, hda_cmd_fn cmd, void *ctx)
{
    const struct hda_widget *pin = hda_widget(c, o->out[i].path.nid[0]);
    if (!pin || HDA_CFG_CONNECTIVITY(pin->config) != 0 || !(pin->pin_caps & HDA_PINCAP_PRESENCE)) return true;
    struct sink s = { cmd, ctx, 0 };
    if (pin->pin_caps & HDA_PINCAP_TRIGGER) send(&s, pin->nid, HDA_VERB_SET_PIN_SENSE, 0);
    uint32_t sense = ask(&s, pin->nid, HDA_VERB_GET_PIN_SENSE, 0);
    return s.err || sense >> 31;
}

int hda_out_mute(const struct hda_codec *c, const struct hda_out *o, bool mute, hda_cmd_fn cmd, void *ctx)
{
    struct sink s = { cmd, ctx, 0 };
    for (unsigned i = 0; i < o->n; i++) set_amps(c, &o->out[i].path, mute, &s);
    return s.err;
}

int hda_out_off(const struct hda_codec *c, const struct hda_out *o, hda_cmd_fn cmd, void *ctx)
{
    struct sink s = { cmd, ctx, 0 };
    speaker_amp(c, false, &s);
    for (unsigned i = 0; i < o->n; i++) {
        const struct hda_path *p = &o->out[i].path;
        send(&s, p->nid[0], HDA_VERB_SET_PIN_CTL, 0);
        send(&s, p->nid[p->n - 1], HDA_VERB_SET_STREAM, 0);
    }
    return s.err;
}
