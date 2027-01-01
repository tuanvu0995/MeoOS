/* Intel HDA codec graph: reading the widgets and finding paths. See hda_codec.h (no kernel dependency;
 * tested by tests/host/test_hda.c). */
#include "hda_codec.h"
#include "hda_out.h"    /* hda_amp_step() */
#include <string.h>

static int param(hda_cmd_fn cmd, void *ctx, unsigned nid, unsigned par, uint32_t *out)
{
    return cmd(ctx, nid, HDA_VERB_GET_PARAM, par, out) < 0 ? HDA_E_IO : 0;
}

/* Read a widget's connection list. Entries are 8 or 16 bits wide and come four or two per response; an
 * entry with its top bit set closes a range that starts at the entry before it. */
static int read_conns(struct hda_widget *w, hda_cmd_fn cmd, void *ctx)
{
    uint32_t len, resp = 0;
    if (param(cmd, ctx, w->nid, HDA_PAR_CONN_LEN, &len)) return HDA_E_IO;
    bool wide = len & 0x80;
    unsigned total = len & 0x7F, per = wide ? 2 : 4, bits = wide ? 16 : 8, prev = 0;
    for (unsigned i = 0; i < total; i++) {
        if (i % per == 0 && cmd(ctx, w->nid, HDA_VERB_GET_CONN, i, &resp) < 0) return HDA_E_IO;
        unsigned e = (resp >> (i % per * bits)) & ((1u << bits) - 1);
        bool range = e >> (bits - 1);
        unsigned nid = e & ((1u << (bits - 1)) - 1);
        for (unsigned v = range && i > 0 && prev < nid ? prev + 1 : nid; v <= nid; v++) {
            if (w->nconn == HDA_MAX_CONNS || v > 0xFF) { w->conn_cut = true; break; }
            w->conn[w->nconn++] = (uint8_t)v;
        }
        prev = nid;
    }
    return 0;
}

static int read_widget(struct hda_widget *w, unsigned nid, unsigned afg, hda_cmd_fn cmd, void *ctx)
{
    memset(w, 0, sizeof(*w));
    w->nid = (uint8_t)nid;
    if (param(cmd, ctx, nid, HDA_PAR_WIDGET_CAPS, &w->caps)) return HDA_E_IO;
    w->type = (uint8_t)HDA_WCAP_TYPE(w->caps);
    /* amplifier and PCM parameters are the widget's own or, without the override bit, the group's */
    unsigned amp_node = w->caps & HDA_WCAP_AMP_OVERRIDE ? nid : afg;
    if ((w->caps & HDA_WCAP_IN_AMP) && param(cmd, ctx, amp_node, HDA_PAR_AMP_IN, &w->amp_in)) return HDA_E_IO;
    if ((w->caps & HDA_WCAP_OUT_AMP) && param(cmd, ctx, amp_node, HDA_PAR_AMP_OUT, &w->amp_out)) return HDA_E_IO;
    if (w->type == HDA_DAC || w->type == HDA_ADC) {
        if (param(cmd, ctx, w->caps & HDA_WCAP_FORMAT_OVERRIDE ? nid : afg, HDA_PAR_PCM, &w->pcm)) return HDA_E_IO;
    }
    if (w->type == HDA_PIN) {
        if (param(cmd, ctx, nid, HDA_PAR_PIN_CAPS, &w->pin_caps)) return HDA_E_IO;
        if (cmd(ctx, nid, HDA_VERB_GET_CONFIG, 0, &w->config) < 0) return HDA_E_IO;
    }
    return w->caps & HDA_WCAP_CONN_LIST ? read_conns(w, cmd, ctx) : 0;
}

int hda_codec_read(struct hda_codec *c, hda_cmd_fn cmd, void *ctx)
{
    uint32_t v, type;
    memset(c, 0, sizeof(*c));
    if (param(cmd, ctx, 0, HDA_PAR_VENDOR, &c->vendor)) return HDA_E_IO;
    if (param(cmd, ctx, 0, HDA_PAR_NODE_COUNT, &v)) return HDA_E_IO;
    unsigned first = (v >> 16) & 0xFF, count = v & 0xFF;
    for (unsigned n = first; n < first + count && n <= 0xFF && !c->afg; n++) {
        if (param(cmd, ctx, n, HDA_PAR_FG_TYPE, &type)) return HDA_E_IO;
        if ((type & 0xFF) == 1) c->afg = (uint8_t)n;
    }
    if (!c->afg) return HDA_E_NO_AUDIO;
    if (param(cmd, ctx, c->afg, HDA_PAR_NODE_COUNT, &v)) return HDA_E_IO;
    first = (v >> 16) & 0xFF;
    count = v & 0xFF;
    for (unsigned n = first; n < first + count && n <= 0xFF; n++) {
        if (c->nwidgets == HDA_MAX_WIDGETS) { c->cut = true; break; }
        int r = read_widget(&c->widget[c->nwidgets], n, c->afg, cmd, ctx);
        if (r) return r;
        c->nwidgets++;
    }
    return 0;
}

const struct hda_widget *hda_widget(const struct hda_codec *c, unsigned nid)
{
    for (unsigned i = 0; i < c->nwidgets; i++) if (c->widget[i].nid == nid) return &c->widget[i];
    return NULL;
}

/* The kernel's (lib/printf.c); the host test supplies its own. It returns what it would have written. */
int ksnprintf(char *buf, size_t n, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

/* How far a line of 'n' bytes is filled after ksnprintf() said 'len': never past its terminating zero */
static size_t filled(size_t at, int len, size_t n) { return at + (size_t)len < n ? at + (size_t)len : n - 1; }

void hda_path_text(const struct hda_codec *c, const struct hda_path *p, const char *role, char *buf, size_t n)
{
    size_t at = filled(0, ksnprintf(buf, n, "%s:", role), n);
    for (unsigned k = 0; k < p->n; k++) {
        const struct hda_widget *w = hda_widget(c, p->nid[k]);
        at = filled(at, ksnprintf(buf + at, n - at, "%s %02x", k ? " <-" : "", p->nid[k]), n);
        if (!w) continue;
        if (w->caps & HDA_WCAP_OUT_AMP)
            at = filled(at, ksnprintf(buf + at, n - at, " (gain %u%s)", hda_amp_step(w->amp_out),
                                      w->amp_out ? "" : ", unknown"), n);
        if ((w->caps & HDA_WCAP_IN_AMP) && k + 1 < p->n)
            at = filled(at, ksnprintf(buf + at, n - at, " (in %u gain %u%s)", p->sel[k], hda_amp_step(w->amp_in),
                                      w->amp_in ? "" : ", unknown"), n);
    }
}

static bool role_is_output(enum hda_role role) { return role <= HDA_ROLE_SPEAKER; }

static unsigned role_device(enum hda_role role)
{
    switch (role) {
    case HDA_ROLE_LINE_OUT:  return HDA_DEV_LINE_OUT;
    case HDA_ROLE_HEADPHONE: return HDA_DEV_HP_OUT;
    case HDA_ROLE_SPEAKER:   return HDA_DEV_SPEAKER;
    case HDA_ROLE_MIC:       return HDA_DEV_MIC_IN;
    default:                 return HDA_DEV_LINE_IN;
    }
}

/* Lower is better; -1: not a pin for this role */
static int pin_rank(const struct hda_widget *w, enum hda_role role)
{
    if (w->type != HDA_PIN || (w->caps & HDA_WCAP_DIGITAL)) return -1;
    if (HDA_CFG_CONNECTIVITY(w->config) == 1 || HDA_CFG_DEVICE(w->config) != role_device(role)) return -1;
    if (!(w->pin_caps & (role_is_output(role) ? HDA_PINCAP_OUT : HDA_PINCAP_IN))) return -1;
    int rank = (int)(HDA_CFG_ASSOCIATION(w->config) << 4 | HDA_CFG_SEQUENCE(w->config));
    if (role == HDA_ROLE_HEADPHONE && (HDA_CFG_LOCATION(w->config) & 0xF) != 2) rank += 0x100;    /* not at the front */
    if (role == HDA_ROLE_MIC && HDA_CFG_CONNECTIVITY(w->config) == 0) rank += 0x100;             /* built in first */
    return rank;
}

unsigned hda_find_pin(const struct hda_codec *c, enum hda_role role, unsigned nth)
{
    /* the nth smallest (rank, nid): few pins, so a plain search for each step */
    int last_rank = -1;
    unsigned last_nid = 0;
    for (unsigned step = 0; ; step++) {
        const struct hda_widget *best = NULL;
        int best_rank = 0;
        for (unsigned i = 0; i < c->nwidgets; i++) {
            const struct hda_widget *w = &c->widget[i];
            int rank = pin_rank(w, role);
            if (rank < 0 || rank < last_rank || (rank == last_rank && w->nid <= last_nid)) continue;
            if (!best || rank < best_rank || (rank == best_rank && w->nid < best->nid)) { best = w; best_rank = rank; }
        }
        if (!best) return 0;
        if (step == nth) return best->nid;
        last_rank = best_rank;
        last_nid = best->nid;
    }
}

static bool is_digital(const struct hda_widget *w) { return w->caps & HDA_WCAP_DIGITAL; }

static bool converter_ok(const struct hda_widget *w, bool digital)
{
    return is_digital(w) == digital && (w->pcm & HDA_PCM_48K) && (w->pcm & HDA_PCM_16BIT);
}

/* Depth-first from widget 'w' (already on the path at position depth) towards the source: a DAC, or for an
 * input the pin 'want'. 'seen' has a bit for every widget index on the way, so a loop in the graph ends. An
 * analog search takes no digital widget; a digital one ends at a digital converter. */
static bool walk(const struct hda_codec *c, const struct hda_widget *w, unsigned want, bool digital, unsigned depth,
                 uint64_t seen, struct hda_path *path)
{
    for (unsigned i = 0; i < w->nconn; i++) {
        const struct hda_widget *src = hda_widget(c, w->conn[i]);
        if (!src) continue;
        uint64_t bit = 1ull << (src - c->widget);
        if ((seen & bit) || depth + 1 >= HDA_PATH_MAX) continue;
        bool end = want ? src->nid == want : src->type == HDA_DAC && converter_ok(src, digital);
        bool through = (src->type == HDA_MIXER || src->type == HDA_SELECTOR) && (digital || !is_digital(src));
        if (!end && !through) continue;
        path->nid[depth + 1] = src->nid;
        path->sel[depth] = (uint8_t)i;
        if (end) { path->n = (uint8_t)(depth + 2); return true; }
        if (walk(c, src, want, digital, depth + 1, seen | bit, path)) return true;
    }
    return false;
}

int hda_find_path(const struct hda_codec *c, enum hda_role role, struct hda_path *path)
{
    for (unsigned nth = 0; ; nth++) {
        unsigned pin = hda_find_pin(c, role, nth);
        if (!pin) return HDA_E_NO_PATH;
        memset(path, 0, sizeof(*path));
        if (role_is_output(role)) {
            const struct hda_widget *w = hda_widget(c, pin);
            path->nid[0] = (uint8_t)pin;
            if (walk(c, w, 0, false, 0, 1ull << (w - c->widget), path)) return 0;
            continue;
        }
        for (unsigned i = 0; i < c->nwidgets; i++) {            /* an input: from every usable ADC back to the pin */
            const struct hda_widget *adc = &c->widget[i];
            if (adc->type != HDA_ADC || !converter_ok(adc, false)) continue;
            path->nid[0] = adc->nid;
            if (walk(c, adc, pin, false, 0, 1ull << i, path)) return 0;
        }
    }
}

static bool digital_out(const struct hda_widget *w)
{
    return w->type == HDA_PIN && is_digital(w) && (w->pin_caps & HDA_PINCAP_OUT);
}

int hda_digital_path_of(const struct hda_codec *c, unsigned pin, struct hda_path *path)
{
    const struct hda_widget *w = hda_widget(c, pin);
    if (!w || !digital_out(w)) return HDA_E_NO_PATH;
    memset(path, 0, sizeof(*path));
    path->nid[0] = w->nid;
    return walk(c, w, 0, true, 0, 1ull << (w - c->widget), path) ? 0 : HDA_E_NO_PATH;
}

int hda_find_digital_path(const struct hda_codec *c, unsigned nth, struct hda_path *path)
{
    for (unsigned i = 0; i < c->nwidgets; i++) {        /* the widgets are kept in node order */
        const struct hda_widget *w = &c->widget[i];
        if (!digital_out(w) || HDA_CFG_CONNECTIVITY(w->config) == 1) continue;
        if (!hda_digital_path_of(c, w->nid, path) && !nth--) return 0;
    }
    return HDA_E_NO_PATH;
}
