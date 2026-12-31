/* The display codec's side of HDMI and DisplayPort sound: see hda_hdmi.h. */
#include "hda_hdmi.h"
#include "hda_out.h"    /* hda_amp_step() */
#include <string.h>

#define SENSE_TRIES     10          /* a pin may report its monitor a little after sound is turned on: */
#define SENSE_WAIT_MS   10          /* 100 ms at most */

/* Intel's display codec of the target PC: a vendor node whose register has a bit that shows every pin and
 * converter (bit 1, left as it is, is about DisplayPort multi-streaming). The pins of its ports 0 to 8. */
#define INTEL_CODEC     0x80862816u
#define INTEL_NODE      0x02
#define INTEL_GET       0xF81
#define INTEL_SET       0x781
#define INTEL_ALL_PINS  0x01

static const uint8_t intel_pins[] = { 0x04, 0x06, 0x08, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f };

struct sink { hda_cmd_fn cmd; void *ctx; int err; };

static uint32_t ask(struct sink *s, unsigned nid, unsigned verb, unsigned payload)
{
    uint32_t resp = 0;
    if (!s->err && s->cmd(s->ctx, nid, verb, payload, &resp) < 0) s->err = HDA_E_IO;
    return resp;
}

static void send(struct sink *s, unsigned nid, unsigned verb, unsigned payload) { (void)ask(s, nid, verb, payload); }

bool hda_eld_takes_pcm(const uint8_t *eld, unsigned len)
{
    if (len < 20) return false;
    unsigned first = 20 + (eld[4] & 0x1F), count = eld[5] >> 4;    /* after the monitor's name */
    for (unsigned i = 0; i < count && first + 3 * i + 3 <= len; i++) {
        const uint8_t *d = &eld[first + 3 * i];                     /* a short audio descriptor (CTA-861) */
        if (((d[0] >> 3) & 0xF) == 1 && (d[0] & 7) >= 1 && (d[1] & 0x04) && (d[2] & 0x01)) return true;
    }
    return false;
}

/* The monitor at a pin: its own ELD where the codec has a valid one, else the graphics driver's */
static bool pin_plays(struct sink *s, unsigned pin, const struct igd_audio_info *info)
{
    uint32_t sense = ask(s, pin, HDA_VERB_GET_PIN_SENSE, 0);
    if (!(sense >> 31)) return false;
    if (sense & (1u << 30)) {
        uint8_t eld[HDA_ELD_MAX];
        unsigned size = ask(s, pin, HDA_VERB_GET_DIP_SIZE, 8) & 0xFF, n = 0;
        while (n < size && n < HDA_ELD_MAX) {
            uint32_t r = ask(s, pin, HDA_VERB_GET_ELD, n);
            if (!(r >> 31)) break;
            eld[n++] = (uint8_t)r;
        }
        if (n) return hda_eld_takes_pcm(eld, n);
    }
    return hda_eld_takes_pcm(info->eld, info->eld_len < sizeof(info->eld) ? info->eld_len : sizeof(info->eld));
}

/* The path of the next pin to look at, 'n' from 0 on: the pin of the monitor's port where the codec's ports are
 * known, else every digital pin in turn */
static bool candidate(const struct hda_codec *c, const struct igd_audio_info *info, unsigned n, struct hda_path *path)
{
    if (c->vendor != INTEL_CODEC) return !hda_find_digital_path(c, n, path);
    return !n && info->port < sizeof(intel_pins) && !hda_digital_path_of(c, intel_pins[info->port], path);
}

static bool find_pin(struct sink *s, const struct hda_codec *c, const struct hda_hdmi_gpu *gpu,
                     const struct igd_audio_info *info, struct hda_path *path)
{
    for (unsigned t = 0; t < SENSE_TRIES && !s->err; t++) {
        if (t) gpu->sleep_ms(SENSE_WAIT_MS);
        for (unsigned n = 0; candidate(c, info, n, path); n++)
            if (pin_plays(s, path->nid[0], info)) return !s->err;
    }
    return false;
}

/* Wake the codec and read it again. Intel's has to be told to show all its pins before every move to D0. */
static void wake(struct sink *s, struct hda_hdmi *h, const struct hda_codec *c)
{
    if (c->vendor == INTEL_CODEC) {
        uint32_t old = ask(s, INTEL_NODE, INTEL_GET, 0);
        send(s, INTEL_NODE, INTEL_SET, (old & 0xFF) | INTEL_ALL_PINS);
    }
    send(s, c->afg, HDA_VERB_SET_POWER, 0);
    if (!s->err) s->err = hda_codec_read(&h->codec, s->cmd, s->ctx);
}

/* The audio InfoFrame (CTA-861): two channels, everything else as in the stream. HDMI sends it with a checksum
 * that makes the bytes add up to zero; DisplayPort has a header of its own. */
static void infoframe(struct sink *s, unsigned pin, bool hdmi)
{
    uint8_t f[14] = { 0x84, 0x01, 0x0A, 0, 0x01 };
    unsigned len = sizeof(f);
    if (hdmi) {
        unsigned sum = 0;
        for (unsigned i = 0; i < len; i++) sum += f[i];
        f[3] = (uint8_t)(0x100 - (sum & 0xFF));
    } else {
        static const uint8_t dp[] = { 0x84, 0x1B, 0x11 << 2, 0x01, 0, 0, 0, 0 };
        len = sizeof(dp);
        memcpy(f, dp, len);
    }
    send(s, pin, HDA_VERB_SET_DIP_INDEX, 0);        /* packet 0, byte 0; the index moves by itself */
    for (unsigned i = 0; i < len; i++) send(s, pin, HDA_VERB_SET_DIP_DATA, f[i]);
    send(s, pin, HDA_VERB_SET_DIP_INDEX, 0);
    send(s, pin, HDA_VERB_SET_DIP_XMIT, HDA_DIP_XMIT_BEST);
}

static void setup(struct sink *s, const struct hda_codec *c, const struct hda_path *p, bool hdmi, unsigned tag)
{
    const struct hda_widget *pin = hda_widget(c, p->nid[0]), *dac = hda_widget(c, p->nid[p->n - 1]);
    for (unsigned i = 0; i < p->n; i++) {
        const struct hda_widget *w = hda_widget(c, p->nid[i]);
        if (w->caps & HDA_WCAP_POWER) send(s, w->nid, HDA_VERB_SET_POWER, 0);
    }
    for (unsigned i = 0; i + 1 < p->n; i++) {       /* a mixer on the way has no selection to make */
        const struct hda_widget *w = hda_widget(c, p->nid[i]);
        if (w->type != HDA_MIXER && w->nconn > 1) send(s, w->nid, HDA_VERB_SET_CONN_SEL, p->sel[i]);
    }
    send(s, dac->nid, HDA_VERB_SET_CHAN_COUNT, 2 - 1);
    send(s, dac->nid, HDA_VERB_SET_FORMAT, HDA_FORMAT_48K_16_2);
    send(s, dac->nid, HDA_VERB_SET_STREAM, tag << 4);
    send(s, dac->nid, HDA_VERB_SET_DIGI_CONVERT, HDA_DIGI_ENABLE);
    if (pin->caps & HDA_WCAP_OUT_AMP)
        send(s, pin->nid, HDA_VERB_SET_AMP, HDA_AMP_OUTPUT | HDA_AMP_BOTH | hda_amp_step(pin->amp_out));
    send(s, pin->nid, HDA_VERB_SET_PIN_CTL, HDA_PINCTL_OUT);
    for (unsigned slot = 0; slot < 8; slot++)       /* channels 0 and 1 to the first two slots, the rest unused */
        send(s, pin->nid, HDA_VERB_SET_CHAN_SLOT, (slot < 2 ? slot : 0xFu) << 4 | slot);
    infoframe(s, pin->nid, hdmi);
}

/* Every verb is tried even after one has failed: a codec that answers again should be left quiet */
static void quiet(const struct hda_codec *c, const struct hda_path *p, hda_cmd_fn cmd, void *ctx)
{
    const struct hda_widget *pin = hda_widget(c, p->nid[0]);
    uint32_t resp;
    unsigned dac = p->nid[p->n - 1];
    cmd(ctx, pin->nid, HDA_VERB_SET_DIP_XMIT, 0, &resp);
    cmd(ctx, dac, HDA_VERB_SET_STREAM, 0, &resp);
    cmd(ctx, dac, HDA_VERB_SET_DIGI_CONVERT, 0, &resp);
    if (pin->caps & HDA_WCAP_OUT_AMP)
        cmd(ctx, pin->nid, HDA_VERB_SET_AMP, HDA_AMP_OUTPUT | HDA_AMP_BOTH | HDA_AMP_MUTE, &resp);
    cmd(ctx, pin->nid, HDA_VERB_SET_PIN_CTL, 0, &resp);
}

int hda_hdmi_start(struct hda_hdmi *h, const struct hda_codec *c, const struct hda_hdmi_gpu *gpu, unsigned tag,
                   hda_cmd_fn cmd, void *ctx)
{
    struct igd_audio_info info;
    memset(&info, 0, sizeof(info));
    h->on = false;
    h->gpu_err = gpu->info(&info);
    if (!h->gpu_err) h->gpu_err = gpu->enable(48000);
    if (h->gpu_err) return HDA_E_NO_PATH;
    struct sink s = { cmd, ctx, 0 };
    wake(&s, h, c);
    if (!s.err && find_pin(&s, &h->codec, gpu, &info, &h->path)) {
        setup(&s, &h->codec, &h->path, info.hdmi, tag);
        if (!s.err) {
            h->on = true;
            return 0;
        }
        quiet(&h->codec, &h->path, cmd, ctx);
    }
    gpu->disable();
    return s.err ? s.err : HDA_E_NO_PATH;
}

void hda_hdmi_stop(struct hda_hdmi *h, const struct hda_hdmi_gpu *gpu, hda_cmd_fn cmd, void *ctx)
{
    if (!h->on) return;
    h->on = false;
    quiet(&h->codec, &h->path, cmd, ctx);
    gpu->disable();
}
