/* Host-side tests of the Intel HDA code that needs no hardware: drivers/hda_codec.c (reading and paths),
 * drivers/hda_out.c, hda_in.c and hda_hdmi.c (every verb that programs an output or the microphone) and drivers/hda_ring.c (position arithmetic), against
 * made-up codecs: a desktop codec with many kinds of widget (two analog DACs behind mixers, rear line-out,
 * front headphone, microphones, line-in, a digital output, an unconnected pin, a loop), a smaller one shaped
 * like a desktop board's, a MacBook Pro's CS4208 and a display codec. The node layouts are invented for the tests; verbs, parameters
 * and bit fields follow Intel's High Definition Audio Specification. Run with tools/audio-test.sh. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../drivers/hda_codec.h"
#include "../../drivers/hda_out.h"
#include "../../drivers/hda_in.h"
#include "../../drivers/hda_hdmi.h"
#include "../../drivers/hda_guard.h"
#include "../../drivers/hda_ring.h"
#include "../../drivers/hda_policy.h"

static int failed, checks;
#define CHECK(c) do { checks++; if (!(c)) { failed++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

#define T(t)        ((uint32_t)(t) << 20)
#define CONN        HDA_WCAP_CONN_LIST
#define PCM_OK      (HDA_PCM_48K | (1u << 5) | HDA_PCM_16BIT)       /* 44.1 and 48 kHz, 16-bit */
#define PCM_HIRES   ((1u << 8) | (1u << 19))                        /* only 96 kHz 24-bit */
#define AFG_AMP_IN  0x80051f17u
#define AFG_AMP_OUT 0x80034a4au
#define DAC_AMP_OUT 0x00025757u

struct node {
    uint8_t  nid;
    uint32_t caps, pcm, pin_caps, config, amp_out;
    uint8_t  nconn;                 /* entries as the codec stores them (a range counts as two) */
    uint16_t conn[24];              /* 0x8000 | nid closes a range */
    bool     wide;                  /* 16-bit entries */
};

/* connectivity << 30 | location << 24 | device << 20 | connection type, colour, misc | association << 4 | sequence */
static const struct node desktop[] = {
    { 0x02, T(HDA_DAC) | HDA_WCAP_STEREO | HDA_WCAP_OUT_AMP | HDA_WCAP_AMP_OVERRIDE | HDA_WCAP_FORMAT_OVERRIDE, PCM_OK, 0, 0, DAC_AMP_OUT, 0, { 0 }, false },
    { 0x03, T(HDA_DAC) | HDA_WCAP_STEREO | HDA_WCAP_FORMAT_OVERRIDE, PCM_OK, 0, 0, 0, 0, { 0 }, false },
    { 0x05, T(HDA_DAC) | HDA_WCAP_STEREO | HDA_WCAP_FORMAT_OVERRIDE, PCM_HIRES, 0, 0, 0, 0, { 0 }, false },
    { 0x06, T(HDA_DAC) | HDA_WCAP_STEREO | HDA_WCAP_DIGITAL | HDA_WCAP_FORMAT_OVERRIDE, PCM_OK, 0, 0, 0, 0, { 0 }, false },
    { 0x08, T(HDA_ADC) | HDA_WCAP_STEREO | HDA_WCAP_IN_AMP | CONN, 0, 0, 0, 0, 2, { 0x22, 0x23 }, false },   /* PCM from the group */
    { 0x09, T(HDA_ADC) | HDA_WCAP_STEREO | HDA_WCAP_DIGITAL | CONN, 0, 0, 0, 0, 1, { 0x1f }, false },
    { 0x0b, T(HDA_MIXER) | HDA_WCAP_STEREO | HDA_WCAP_IN_AMP | CONN, 0, 0, 0, 0, 2, { 0x18, 0x80 | 0x1b }, false },   /* a range: 0x18..0x1b */
    { 0x0c, T(HDA_MIXER) | HDA_WCAP_STEREO | HDA_WCAP_IN_AMP | CONN, 0, 0, 0, 0, 2, { 0x02, 0x0b }, false },
    { 0x0d, T(HDA_MIXER) | HDA_WCAP_STEREO | HDA_WCAP_IN_AMP | CONN, 0, 0, 0, 0, 3, { 0x05, 0x03, 0x0b }, false },
    { 0x14, T(HDA_PIN) | HDA_WCAP_STEREO | HDA_WCAP_OUT_AMP | CONN, 0, HDA_PINCAP_OUT, 0x01014010, 0, 2, { 0x0c, 0x0d }, false },      /* rear line-out, front pair */
    { 0x15, T(HDA_PIN) | HDA_WCAP_STEREO | CONN, 0, HDA_PINCAP_OUT, 0x01011011, 0, 1, { 0x0d }, false },                              /* rear line-out, surround */
    { 0x16, T(HDA_PIN) | HDA_WCAP_STEREO | CONN, 0, HDA_PINCAP_OUT, 0x411111f0, 0, 1, { 0x0c }, false },                              /* nothing wired */
    { 0x17, T(HDA_PIN) | HDA_WCAP_STEREO | CONN, 0, HDA_PINCAP_OUT, 0x90170110, 0, 1, { 0x24 }, false },                              /* built-in speaker behind a loop */
    { 0x18, T(HDA_PIN) | HDA_WCAP_STEREO | CONN, 0, HDA_PINCAP_IN | HDA_PINCAP_OUT, 0x01a19030, 0, 1, { 0x0c }, false },              /* rear microphone */
    { 0x19, T(HDA_PIN) | HDA_WCAP_STEREO, 0, HDA_PINCAP_IN, 0x02a19031, 0, 0, { 0 }, false },                                         /* front microphone */
    { 0x1a, T(HDA_PIN) | HDA_WCAP_STEREO, 0, HDA_PINCAP_IN, 0x0181303f, 0, 0, { 0 }, false },                                         /* rear line-in */
    { 0x1b, T(HDA_PIN) | HDA_WCAP_STEREO | CONN, 0, HDA_PINCAP_OUT | HDA_PINCAP_IN, 0x02214020, 0, 2, { 0x0c, 0x0d }, false },        /* front headphone */
    { 0x1c, T(HDA_PIN) | HDA_WCAP_STEREO | CONN, 0, HDA_PINCAP_OUT, 0x0121401f, 0, 1, { 0x0d }, false },                              /* rear headphone */
    { 0x1d, T(HDA_PIN) | HDA_WCAP_STEREO, 0, HDA_PINCAP_OUT, 0x01a19032, 0, 0, { 0 }, false },                                        /* says microphone, cannot take input */
    { 0x1e, T(HDA_PIN) | HDA_WCAP_DIGITAL | CONN, 0, HDA_PINCAP_OUT, 0x01451120, 0, 1, { 0x06 }, false },                             /* digital out */
    { 0x1f, T(HDA_PIN) | HDA_WCAP_DIGITAL, 0, HDA_PINCAP_IN, 0x01c51130, 0, 0, { 0 }, false },                                        /* digital in */
    { 0x22, T(HDA_SELECTOR) | HDA_WCAP_STEREO | CONN, 0, 0, 0, 0, 2, { 0x19, 0x1a }, true },                                          /* 16-bit entries */
    { 0x23, T(HDA_MIXER) | HDA_WCAP_STEREO | HDA_WCAP_IN_AMP | CONN, 0, 0, 0, 0, 4, { 0x18, 0x19, 0x1a, 0x0b }, false },
    { 0x24, T(HDA_MIXER) | CONN, 0, 0, 0, 0, 1, { 0x25 }, false },                                                                    /* 0x24 and 0x25 feed each other */
    { 0x25, T(HDA_MIXER) | CONN, 0, 0, 0, 0, 2, { 0x24, 0x26 }, false },
    { 0x26, T(HDA_MIXER) | CONN, 0, 0, 0, 0, 20, { 0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x3b, 0x3c,
                                                 0x3d, 0x3e, 0x3f, 0x40, 0x41, 0x42, 0x43 }, false },                              /* more than is kept */
};

/* A desktop board's codec in the usual shape: rear line-out and front headphone, each behind a mixer that also
 * takes a loop-back from the microphone, and an amplifier line (EAPD) on the line-out pin. */
#define OWN     HDA_WCAP_AMP_OVERRIDE
#define PWR     HDA_WCAP_POWER
static const struct node realtek[] = {
    { 0x02, T(HDA_DAC) | HDA_WCAP_STEREO | HDA_WCAP_OUT_AMP | OWN | PWR | HDA_WCAP_FORMAT_OVERRIDE, PCM_OK, 0, 0, DAC_AMP_OUT, 0, { 0 }, false },
    { 0x03, T(HDA_DAC) | HDA_WCAP_STEREO | HDA_WCAP_OUT_AMP | OWN | PWR | HDA_WCAP_FORMAT_OVERRIDE, PCM_OK, 0, 0, DAC_AMP_OUT, 0, { 0 }, false },
    { 0x0b, T(HDA_MIXER) | HDA_WCAP_STEREO | HDA_WCAP_IN_AMP | CONN, 0, 0, 0, 0, 1, { 0x18 }, false },
    { 0x0c, T(HDA_MIXER) | HDA_WCAP_STEREO | HDA_WCAP_IN_AMP | CONN, 0, 0, 0, 0, 2, { 0x02, 0x0b }, false },
    { 0x0d, T(HDA_MIXER) | HDA_WCAP_STEREO | HDA_WCAP_IN_AMP | CONN, 0, 0, 0, 0, 2, { 0x03, 0x0b }, false },
    { 0x14, T(HDA_PIN) | HDA_WCAP_STEREO | HDA_WCAP_OUT_AMP | OWN | PWR | CONN, 0, HDA_PINCAP_OUT | HDA_PINCAP_EAPD, 0x01014010, 0x80000000u, 2, { 0x0c, 0x0d }, false },
    { 0x17, T(HDA_PIN) | HDA_WCAP_STEREO | CONN, 0, HDA_PINCAP_OUT, 0x411111f0, 0, 1, { 0x0c }, false },
    { 0x18, T(HDA_PIN) | HDA_WCAP_STEREO, 0, HDA_PINCAP_IN, 0x01a19030, 0, 0, { 0 }, false },
    { 0x1b, T(HDA_PIN) | HDA_WCAP_STEREO | HDA_WCAP_OUT_AMP | OWN | PWR | CONN, 0, HDA_PINCAP_OUT | HDA_PINCAP_HEADPHONE, 0x02214020, 0x80000000u, 2, { 0x0f, 0x0d }, false },
};

/* A display codec: digital converters and HDMI pins, one of them not wired on this board */
#define DIG     HDA_WCAP_DIGITAL
static const struct node display[] = {
    { 0x02, T(HDA_DAC) | HDA_WCAP_STEREO | DIG | HDA_WCAP_FORMAT_OVERRIDE, PCM_OK, 0, 0, 0, 0, { 0 }, false },
    { 0x03, T(HDA_DAC) | HDA_WCAP_STEREO | DIG | HDA_WCAP_FORMAT_OVERRIDE, PCM_OK, 0, 0, 0, 0, { 0 }, false },
    { 0x05, T(HDA_PIN) | HDA_WCAP_STEREO | DIG | CONN, 0, HDA_PINCAP_OUT | HDA_PINCAP_HDMI, 0x18560010, 0, 2, { 0x02, 0x03 }, false },
    { 0x06, T(HDA_PIN) | HDA_WCAP_STEREO | DIG | CONN, 0, HDA_PINCAP_OUT | HDA_PINCAP_HDMI, 0x411111f0, 0, 2, { 0x02, 0x03 }, false },
    { 0x07, T(HDA_PIN) | HDA_WCAP_STEREO | DIG | CONN, 0, HDA_PINCAP_OUT | HDA_PINCAP_DP, 0x18560020, 0, 2, { 0x03, 0x02 }, false },
};

/* every verb that changes something, as sent */
struct sent { uint8_t nid; uint16_t verb, payload; };
static struct sent sent[128];
static unsigned nsent;

/* the codec the verbs are answered from, with switches for the special cases */
static const struct node *nodes = desktop;
static unsigned nnodes = sizeof(desktop) / sizeof(desktop[0]);
static unsigned fg_type = 1, widget_count = 0x25, cut_conn_of, calls;
static uint32_t vendor_id = 0x12345678;
static int fail_at = -1;

static int fake(void *ctx, unsigned nid, unsigned verb, unsigned payload, uint32_t *resp)
{
    (void)ctx;
    if ((int)calls++ == fail_at) return -1;
    *resp = 0;
    if (verb < 0xF00 && verb != HDA_VERB_GET_FORMAT && verb != 0xB && nsent < 128)
        sent[nsent++] = (struct sent){ (uint8_t)nid, (uint16_t)verb, (uint16_t)payload };
    if (nid == 0) {
        if (verb == HDA_VERB_GET_PARAM && payload == HDA_PAR_VENDOR) *resp = vendor_id;
        if (verb == HDA_VERB_GET_PARAM && payload == HDA_PAR_NODE_COUNT) *resp = 1u << 16 | 1;
        return 0;
    }
    if (nid == 1) {
        if (verb != HDA_VERB_GET_PARAM) return 0;
        if (payload == HDA_PAR_FG_TYPE) *resp = 0x100 | fg_type;
        if (payload == HDA_PAR_NODE_COUNT) *resp = 2u << 16 | widget_count;
        if (payload == HDA_PAR_PCM) *resp = PCM_OK;
        if (payload == HDA_PAR_AMP_IN) *resp = AFG_AMP_IN;
        if (payload == HDA_PAR_AMP_OUT) *resp = AFG_AMP_OUT;
        return 0;
    }
    const struct node *n = NULL;
    for (unsigned i = 0; i < nnodes; i++) if (nodes[i].nid == nid) n = &nodes[i];
    if (!n) {                                   /* a hole in the numbering: a vendor widget with nothing in it */
        if (verb == HDA_VERB_GET_PARAM && payload == HDA_PAR_WIDGET_CAPS) *resp = T(HDA_VENDOR);
        return 0;
    }
    unsigned nconn = nid == cut_conn_of ? 0 : n->nconn;
    if (verb == HDA_VERB_GET_CONFIG) *resp = n->config;
    else if (verb == HDA_VERB_GET_CONN) {
        unsigned per = n->wide ? 2 : 4, bits = n->wide ? 16 : 8;
        for (unsigned k = 0; k < per && payload + k < nconn; k++) {
            uint32_t e = n->conn[payload + k];
            if (n->wide && (e & 0x80)) e = (e & 0x7f) | 0x8000;
            *resp |= e << (k * bits);
        }
    } else if (verb == HDA_VERB_GET_PARAM) {
        switch (payload) {
        case HDA_PAR_WIDGET_CAPS: *resp = n->caps; break;
        case HDA_PAR_PCM:         *resp = n->pcm; break;
        case HDA_PAR_PIN_CAPS:    *resp = n->pin_caps; break;
        case HDA_PAR_CONN_LEN:    *resp = nconn | (n->wide ? 0x80 : 0); break;
        case HDA_PAR_AMP_OUT:     *resp = n->amp_out; break;
        }
    }
    return 0;
}

static struct hda_codec c;

static bool path_is(const struct hda_path *p, unsigned n, const uint8_t *nid, const uint8_t *sel)
{
    return p->n == n && !memcmp(p->nid, nid, n) && !memcmp(p->sel, sel, n - 1);
}
#define PATH(p, n, ...) path_is(p, n, (const uint8_t[]){ __VA_ARGS__ }, (const uint8_t[]){ SEL })

static void test_read(void)
{
    calls = 0;
    CHECK(hda_codec_read(&c, fake, NULL) == 0);
    printf("  hda: %u widgets read with %u verbs, struct hda_codec is %u bytes\n", c.nwidgets, calls, (unsigned)sizeof(c));
    CHECK(c.vendor == 0x12345678 && c.afg == 1 && c.nwidgets == 0x25 && !c.cut);
    CHECK(hda_widget(&c, 0x02) && hda_widget(&c, 0x26) && !hda_widget(&c, 0x01) && !hda_widget(&c, 0x27));
    const struct hda_widget *w = hda_widget(&c, 0x02);
    CHECK(w->type == HDA_DAC && w->pcm == PCM_OK && w->amp_out == DAC_AMP_OUT && w->amp_in == 0 && w->nconn == 0);
    w = hda_widget(&c, 0x08);                   /* no overrides: the group's PCM and amplifier parameters */
    CHECK(w->type == HDA_ADC && w->pcm == PCM_OK && w->amp_in == AFG_AMP_IN && w->nconn == 2 && w->conn[0] == 0x22 && w->conn[1] == 0x23);
    w = hda_widget(&c, 0x14);
    CHECK(w->type == HDA_PIN && w->config == 0x01014010 && w->pin_caps == HDA_PINCAP_OUT && w->amp_out == AFG_AMP_OUT);
    CHECK(HDA_CFG_CONNECTIVITY(w->config) == 0 && HDA_CFG_LOCATION(w->config) == 1 && HDA_CFG_DEVICE(w->config) == HDA_DEV_LINE_OUT
          && HDA_CFG_ASSOCIATION(w->config) == 1 && HDA_CFG_SEQUENCE(w->config) == 0);
    w = hda_widget(&c, 0x0b);                   /* a range in the list is expanded */
    CHECK(w->nconn == 4 && w->conn[0] == 0x18 && w->conn[1] == 0x19 && w->conn[2] == 0x1a && w->conn[3] == 0x1b && !w->conn_cut);
    w = hda_widget(&c, 0x22);                   /* 16-bit entries */
    CHECK(w->type == HDA_SELECTOR && w->nconn == 2 && w->conn[0] == 0x19 && w->conn[1] == 0x1a);
    w = hda_widget(&c, 0x0d);
    CHECK(w->nconn == 3 && w->conn[2] == 0x0b);
    w = hda_widget(&c, 0x26);                   /* a list longer than is kept: cut and marked */
    CHECK(w->nconn == HDA_MAX_CONNS && w->conn_cut && w->conn[15] == 0x3f);
    w = hda_widget(&c, 0x04);                   /* a hole in the numbering */
    CHECK(w && w->type == HDA_VENDOR && w->nconn == 0);
}

static void test_paths(void)
{
    struct hda_path p;
    CHECK(hda_codec_read(&c, fake, NULL) == 0);
    /* pins by role, best first */
    CHECK(hda_find_pin(&c, HDA_ROLE_LINE_OUT, 0) == 0x14 && hda_find_pin(&c, HDA_ROLE_LINE_OUT, 1) == 0x15
          && hda_find_pin(&c, HDA_ROLE_LINE_OUT, 2) == 0);
    CHECK(hda_find_pin(&c, HDA_ROLE_HEADPHONE, 0) == 0x1b && hda_find_pin(&c, HDA_ROLE_HEADPHONE, 1) == 0x1c);  /* front first */
    CHECK(hda_find_pin(&c, HDA_ROLE_MIC, 0) == 0x18 && hda_find_pin(&c, HDA_ROLE_MIC, 1) == 0x19
          && hda_find_pin(&c, HDA_ROLE_MIC, 2) == 0);                  /* 0x1d cannot take input */
    CHECK(hda_find_pin(&c, HDA_ROLE_LINE_IN, 0) == 0x1a && hda_find_pin(&c, HDA_ROLE_SPEAKER, 0) == 0x17);

#define SEL 0, 0
    CHECK(hda_find_path(&c, HDA_ROLE_LINE_OUT, &p) == 0 && PATH(&p, 3, 0x14, 0x0c, 0x02));
    CHECK(hda_find_path(&c, HDA_ROLE_HEADPHONE, &p) == 0 && PATH(&p, 3, 0x1b, 0x0c, 0x02));
#undef SEL
#define SEL 1, 0
    CHECK(hda_find_path(&c, HDA_ROLE_MIC, &p) == 0 && PATH(&p, 3, 0x08, 0x23, 0x18));      /* not through the selector */
#undef SEL
#define SEL 0, 1
    CHECK(hda_find_path(&c, HDA_ROLE_LINE_IN, &p) == 0 && PATH(&p, 3, 0x08, 0x22, 0x1a));
#undef SEL
    /* the speaker's only way is a loop with a dead end: no path, and the search ends */
    CHECK(hda_find_path(&c, HDA_ROLE_SPEAKER, &p) == HDA_E_NO_PATH);

    /* the best pin has no way to a DAC: the next one is taken, and the 96 kHz-only DAC on its way is passed over */
    cut_conn_of = 0x14;
    CHECK(hda_codec_read(&c, fake, NULL) == 0);
#define SEL 0, 1
    CHECK(hda_find_path(&c, HDA_ROLE_LINE_OUT, &p) == 0 && PATH(&p, 3, 0x15, 0x0d, 0x03));
#undef SEL
    /* without the mixer both microphones need, the front one is reached through the selector */
    cut_conn_of = 0x23;
    CHECK(hda_codec_read(&c, fake, NULL) == 0);
#define SEL 0, 0
    CHECK(hda_find_path(&c, HDA_ROLE_MIC, &p) == 0 && PATH(&p, 3, 0x08, 0x22, 0x19));
#undef SEL
    cut_conn_of = 0x08;                         /* an ADC with no inputs: no microphone at all */
    CHECK(hda_codec_read(&c, fake, NULL) == 0);
    CHECK(hda_find_path(&c, HDA_ROLE_MIC, &p) == HDA_E_NO_PATH && hda_find_path(&c, HDA_ROLE_LINE_IN, &p) == HDA_E_NO_PATH);
    cut_conn_of = 0;
}

static void test_errors(void)
{
    struct hda_path p;
    /* the codec stops answering at any verb: an error, never a half-read codec taken for a whole one */
    calls = 0;
    CHECK(hda_codec_read(&c, fake, NULL) == 0);
    unsigned total = calls;
    int io = 0;
    for (unsigned k = 0; k < total; k++) {
        calls = 0;
        fail_at = (int)k;
        if (hda_codec_read(&c, fake, NULL) == HDA_E_IO) io++;
    }
    fail_at = -1;
    CHECK(io == (int)total);

    fg_type = 2;                                /* a modem function group only */
    CHECK(hda_codec_read(&c, fake, NULL) == HDA_E_NO_AUDIO);
    fg_type = 1;

    widget_count = 60;                          /* more widgets than are kept */
    CHECK(hda_codec_read(&c, fake, NULL) == 0 && c.nwidgets == HDA_MAX_WIDGETS && c.cut);
    CHECK(hda_find_path(&c, HDA_ROLE_LINE_OUT, &p) == 0);
    widget_count = 0;                           /* an empty group */
    CHECK(hda_codec_read(&c, fake, NULL) == 0 && c.nwidgets == 0);
    CHECK(hda_find_path(&c, HDA_ROLE_LINE_OUT, &p) == HDA_E_NO_PATH && hda_find_pin(&c, HDA_ROLE_MIC, 0) == 0);
    widget_count = 0x25;
}

static void use_codec(const struct node *table, unsigned n, unsigned last_nid)
{
    nodes = table;
    nnodes = n;
    widget_count = last_nid - 1;
    CHECK(hda_codec_read(&c, fake, NULL) == 0);
}
#define USE(t, last) use_codec(t, sizeof(t) / sizeof(t[0]), last)

/* What was sent is exactly 'want', then the record is emptied */
static void check_sent(const char *what, const struct sent *want, unsigned n)
{
    bool same = nsent == n;
    for (unsigned i = 0; same && i < n; i++)
        same = sent[i].nid == want[i].nid && sent[i].verb == want[i].verb && sent[i].payload == want[i].payload;
    checks++;
    if (!same) {
        failed++;
        printf("FAIL %s: %u verbs sent, %u wanted\n", what, nsent, n);
        for (unsigned i = 0; i < nsent; i++) printf("  %02x %03x %04x\n", sent[i].nid, sent[i].verb, sent[i].payload);
    }
    /* whatever the sequence: only the verbs the driver may write, and no amplifier above 0 dB */
    for (unsigned i = 0; i < nsent; i++) {
        unsigned v = sent[i].verb;
        CHECK(v == HDA_VERB_SET_AMP || v == HDA_VERB_SET_FORMAT || v == HDA_VERB_SET_CONN_SEL || v == HDA_VERB_SET_POWER
              || v == HDA_VERB_SET_STREAM || v == HDA_VERB_SET_PIN_CTL || v == HDA_VERB_SET_EAPD
              || (c.vendor == 0x10134208 && (v == HDA_VERB_SET_PROC_STATE || v == HDA_VERB_SET_COEF_INDEX
                  || v == HDA_VERB_SET_PROC_COEF || v == HDA_VERB_SET_GPIO_MASK || v == HDA_VERB_SET_GPIO_DIR
                  || v == HDA_VERB_SET_GPIO_DATA)));
        if (v != HDA_VERB_SET_AMP) continue;
        const struct hda_widget *w = hda_widget(&c, sent[i].nid);
        uint32_t caps = sent[i].payload & HDA_AMP_OUTPUT ? w->amp_out : w->amp_in;
        CHECK((sent[i].payload & 0x7F) <= (caps & 0x7F));
    }
    nsent = 0;
}
#define SENT(what, ...) do { const struct sent want[] = { __VA_ARGS__ }; check_sent(what, want, sizeof(want) / sizeof(want[0])); } while (0)

static void test_output(void)
{
    struct hda_out o;
    CHECK(hda_amp_step(DAC_AMP_OUT) == 0x57 && hda_amp_step(AFG_AMP_IN) == 0x17 && hda_amp_step(0x80000000u) == 0);
    CHECK(hda_amp_step(0) == 0 && hda_amp_step(0x00002060) == 0x20);    /* nothing known; an offset past the end */

    USE(realtek, 0x1b);
    nsent = 0;
    CHECK(hda_out_plan(&c, &o) == 0 && o.n == 2);
    CHECK(o.out[0].role == HDA_ROLE_LINE_OUT && o.out[0].path.nid[0] == 0x14 && o.out[0].path.nid[2] == 0x02);
    CHECK(o.out[1].role == HDA_ROLE_HEADPHONE && o.out[1].path.nid[0] == 0x1b && o.out[1].path.nid[2] == 0x03
          && o.out[1].path.sel[0] == 1);
    CHECK(nsent == 0);                                                  /* choosing sends nothing */

    CHECK(hda_out_setup(&c, &o, 1, fake, NULL) == 0);
    SENT("setup",
         { 0x01, 0x705, 0 },
         { 0x14, 0x705, 0 }, { 0x02, 0x705, 0 },
         { 0x14, 3, 0xB080 }, { 0x0c, 3, 0x7080 }, { 0x02, 3, 0xB080 },
         { 0x14, 0x701, 0 }, { 0x0c, 3, 0x7180 },
         { 0x14, 0x707, 0x40 }, { 0x14, 0x70C, 0x02 }, { 0x02, 2, 0x0011 }, { 0x02, 0x706, 0x10 },
         { 0x1b, 0x705, 0 }, { 0x03, 0x705, 0 },
         { 0x1b, 3, 0xB080 }, { 0x0d, 3, 0x7080 }, { 0x03, 3, 0xB080 },
         { 0x1b, 0x701, 1 }, { 0x0d, 3, 0x7180 },
         { 0x1b, 0x707, 0xC0 }, { 0x03, 2, 0x0011 }, { 0x03, 0x706, 0x10 });

    CHECK(hda_out_mute(&c, &o, false, fake, NULL) == 0);
    SENT("unmute",
         { 0x14, 3, 0xB000 }, { 0x0c, 3, 0x7017 }, { 0x02, 3, 0xB057 },
         { 0x1b, 3, 0xB000 }, { 0x0d, 3, 0x7017 }, { 0x03, 3, 0xB057 });
    CHECK(hda_out_mute(&c, &o, true, fake, NULL) == 0);
    SENT("mute",
         { 0x14, 3, 0xB080 }, { 0x0c, 3, 0x7080 }, { 0x02, 3, 0xB080 },
         { 0x1b, 3, 0xB080 }, { 0x0d, 3, 0x7080 }, { 0x03, 3, 0xB080 });
    CHECK(hda_out_off(&c, &o, fake, NULL) == 0);
    SENT("off", { 0x14, 0x707, 0 }, { 0x02, 0x706, 0 }, { 0x1b, 0x707, 0 }, { 0x03, 0x706, 0 });

    /* a codec that stops answering: an error, and nothing more is sent */
    calls = 0;
    fail_at = 3;
    CHECK(hda_out_setup(&c, &o, 1, fake, NULL) == HDA_E_IO && calls == 4);
    fail_at = -1;
    nsent = 0;

    /* no line-out and no headphone: the speaker */
    static const struct node speaker[] = {
        { 0x02, T(HDA_DAC) | HDA_WCAP_STEREO | HDA_WCAP_FORMAT_OVERRIDE, PCM_OK, 0, 0, 0, 0, { 0 }, false },
        { 0x03, T(HDA_PIN) | HDA_WCAP_STEREO | CONN, 0, HDA_PINCAP_OUT, 0x90170110, 0, 1, { 0x02 }, false },
    };
    USE(speaker, 0x03);
    CHECK(hda_out_plan(&c, &o) == 0 && o.n == 1 && o.out[0].role == HDA_ROLE_SPEAKER);
}

static void test_display(void)
{
    struct hda_out o;
    struct hda_path p;
    CHECK(hda_find_digital_path(&c, 0, &p) == 0 && p.nid[0] == 0x1e && p.nid[1] == 0x06);   /* the S/PDIF output */
    USE(display, 0x07);
    CHECK(hda_out_plan(&c, &o) == HDA_E_NO_PATH);                   /* never taken for an analog output */
    CHECK(hda_find_digital_path(&c, 0, &p) == 0 && p.n == 2 && p.nid[0] == 0x05 && p.nid[1] == 0x02);
    CHECK(hda_find_digital_path(&c, 1, &p) == 0 && p.nid[0] == 0x07 && p.nid[1] == 0x03);
    CHECK(hda_find_digital_path(&c, 2, &p) == HDA_E_NO_PATH);       /* 0x06 is not wired */
}

static void test_ring(void)
{
    struct hda_ring r;
    uint64_t first;
    hda_ring_reset(&r, 8, 100);
    CHECK(hda_ring_space(&r, 4) == 3);                              /* the silent first period counts */
    CHECK(hda_ring_put(&r) == 1 && hda_ring_put(&r) == 2 && hda_ring_put(&r) == 3 && hda_ring_space(&r, 4) == 0);
    CHECK(hda_ring_advance(&r, 50, 5000, &first) == 0 && hda_ring_space(&r, 4) == 0);
    CHECK(hda_ring_advance(&r, 120, 5000, &first) == 1 && first == 0 && hda_ring_space(&r, 4) == 1);
    CHECK(hda_ring_put(&r) == 4);
    CHECK(hda_ring_advance(&r, 700, 40000, &first) == 6 && first == 1);   /* an underrun: all of it was played */
    CHECK(hda_ring_space(&r, 4) == 4 && hda_ring_put(&r) == 0);     /* ... period 7 plays: write period 8, slot 0 */
    CHECK(hda_ring_advance(&r, 30, 5000, &first) == 1 && first == 7 && r.played == 830);    /* round the end */
    CHECK(hda_ring_advance(&r, 30, 5000, &first) == 0);
    CHECK(hda_ring_advance(&r, 9999, 5000, &first) == 0 && r.played == 830);    /* nonsense changes nothing */
    CHECK(!r.lapped);
    CHECK(hda_ring_advance(&r, 130, 60000, &first) == 8 && r.lapped == 1);      /* too late to follow: silence all */
    CHECK(hda_ring_put(&r) == (unsigned)((r.played / 100 + 1) % 8));
}

/* lib/printf.c's contract, on the host's vsnprintf: the whole length is returned, also when cut */
int ksnprintf(char *buf, size_t n, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int len = vsnprintf(buf, n, fmt, ap);
    va_end(ap);
    return len;
}

/* The longest log line of a path: HDA_PATH_MAX widgets, each with both amplifiers and the longest numbers. The
 * buffers are allocated to size, so that the address sanitizer sees a write past them. */
static void test_path_text(void)
{
    for (unsigned unknown = 0; unknown < 2; unknown++) {
        struct hda_codec c = { .nwidgets = HDA_PATH_MAX };
        struct hda_path p = { .n = HDA_PATH_MAX };
        for (unsigned i = 0; i < HDA_PATH_MAX; i++) {
            c.widget[i] = (struct hda_widget){ .nid = (uint8_t)(0xf0 + i), .caps = HDA_WCAP_IN_AMP | HDA_WCAP_OUT_AMP,
                                               .amp_in = unknown ? 0 : 0x7f7f, .amp_out = unknown ? 0 : 0x7f7f };
            p.nid[i] = c.widget[i].nid;
        }
        for (unsigned i = 0; i + 1 < HDA_PATH_MAX; i++) p.sel[i] = HDA_MAX_CONNS - 1;

        char *line = malloc(HDA_PATH_TEXT);
        hda_path_text(&c, &p, "headphone", line, HDA_PATH_TEXT);
        const char *end = unknown ? " <- f5 (gain 0, unknown)" : " <- f5 (gain 127)";
        CHECK(strlen(line) > strlen(end) && !strcmp(line + strlen(line) - strlen(end), end));    /* nothing cut */

        static const size_t sizes[] = { 1, 8, 40, 120 };
        for (unsigned s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
            char *cut = malloc(sizes[s]);
            hda_path_text(&c, &p, "headphone", cut, sizes[s]);
            CHECK(strlen(cut) == sizes[s] - 1 && !memcmp(cut, line, sizes[s] - 1));
            free(cut);
        }
        free(line);
    }
}

/* A made-up monitor on one pin of a made-up display codec, and a stand-in for the graphics driver */
static struct {
    unsigned monitor_pin;           /* 0: none */
    bool codec_eld;                 /* the codec has the monitor's ELD */
    unsigned present_after;         /* sense queries of that pin before it reports the monitor */
    int fail_verb;                  /* this verb is not answered */
    int info_err, enable_err;
    bool hdmi, enabled;
    uint8_t port, vendor_reg;       /* of Intel's codec: the monitor's port, the vendor node's register */
    uint32_t vendor;
    unsigned disables, slept, verbs, order_wrong;
} mon;

/* one 16-bit stereo LPCM descriptor at 32 to 48 kHz after a 4-byte name */
static const uint8_t eld[] = { 0x10, 0, 6, 0, 0x04, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                               'T', 'E', 'S', 'T', 0x09, 0x07, 0x07 };

static int gpu_info(struct igd_audio_info *o)
{
    if (mon.info_err) return mon.info_err;
    memcpy(o->eld, eld, sizeof(eld));
    o->eld_len = sizeof(eld);
    o->hdmi = mon.hdmi;
    o->port = mon.port;
    return 0;
}
static int gpu_enable(uint32_t rate)
{
    CHECK(rate == 48000);
    if (mon.verbs) mon.order_wrong++;           /* sound is turned on before the codec is touched */
    if (mon.enable_err) return mon.enable_err;
    mon.enabled = true;
    return 0;
}
static void gpu_disable(void) { mon.enabled = false; mon.disables++; }
static void gpu_sleep(unsigned ms) { mon.slept += ms; }
static const struct hda_hdmi_gpu fake_gpu = { gpu_info, gpu_enable, gpu_disable, gpu_sleep };

static struct sent hsent[64];
static unsigned nhsent;

/* Intel's codec as the PC shows it: nodes 03 and 04 until the vendor verb, then the rest */
static const struct node intel[] = {
    { 0x03, T(HDA_DAC) | HDA_WCAP_STEREO | DIG | HDA_WCAP_FORMAT_OVERRIDE, PCM_OK, 0, 0, 0, 0, { 0 }, false },
    { 0x04, T(HDA_PIN) | HDA_WCAP_STEREO | DIG | CONN, 0, HDA_PINCAP_OUT | HDA_PINCAP_HDMI, 0x18560010, 0, 1, { 0x03 }, false },
    { 0x05, T(HDA_DAC) | HDA_WCAP_STEREO | DIG | HDA_WCAP_FORMAT_OVERRIDE, PCM_OK, 0, 0, 0, 0, { 0 }, false },
    { 0x06, T(HDA_PIN) | HDA_WCAP_STEREO | DIG | CONN, 0, HDA_PINCAP_OUT | HDA_PINCAP_HDMI, 0x411111f0, 0, 2, { 0x05, 0x03 }, false },
};

static int display_cmd(void *ctx, unsigned nid, unsigned verb, unsigned payload, uint32_t *resp)
{
    mon.verbs++;
    *resp = 0;
    if ((int)verb == mon.fail_verb) return -1;
    if (verb == HDA_VERB_GET_PARAM || verb == HDA_VERB_GET_CONN || verb == HDA_VERB_GET_CONFIG) {
        if (mon.vendor == 0x80862816u) widget_count = mon.vendor_reg & 1 ? 5 : 3;
        int r = fake(ctx, nid, verb, payload, resp);
        if (nid == 0 && payload == HDA_PAR_VENDOR && verb == HDA_VERB_GET_PARAM) *resp = mon.vendor;
        return r;
    }
    if (nid == 0x02 && verb == 0xF81) { *resp = mon.vendor_reg; return 0; }
    if (nid == 0x02 && verb == 0x781) mon.vendor_reg = (uint8_t)payload;
    if (verb == HDA_VERB_GET_PIN_SENSE && nid == mon.monitor_pin) {
        if (mon.present_after) mon.present_after--;
        else *resp = 1u << 31 | (mon.codec_eld ? 1u << 30 : 0);
    } else if (verb == HDA_VERB_GET_DIP_SIZE) {
        *resp = sizeof(eld);
    } else if (verb == HDA_VERB_GET_ELD) {
        *resp = payload < sizeof(eld) ? 1u << 31 | eld[payload] : 0;
    } else if (verb < 0xF00 && nhsent < 64) {
        hsent[nhsent++] = (struct sent){ (uint8_t)nid, (uint16_t)verb, (uint16_t)payload };
    }
    return 0;
}

static void monitor(unsigned pin)
{
    memset(&mon, 0, sizeof(mon));
    mon.monitor_pin = pin;
    mon.codec_eld = mon.hdmi = true;
    mon.fail_verb = -1;
    mon.vendor = 0x12345678;
    nhsent = 0;
}

static bool sent_is(const struct sent *want, unsigned n)
{
    bool same = nhsent == n;
    for (unsigned i = 0; same && i < n; i++)
        same = hsent[i].nid == want[i].nid && hsent[i].verb == want[i].verb && hsent[i].payload == want[i].payload;
    if (!same) for (unsigned i = 0; i < nhsent; i++) printf("  %02x %03x %04x\n", hsent[i].nid, hsent[i].verb, hsent[i].payload);
    nhsent = 0;
    return same;
}

static void test_hdmi(void)
{
    struct hda_hdmi h = { 0 };
    USE(display, 0x07);

    CHECK(hda_eld_takes_pcm(eld, sizeof(eld)));
    CHECK(!hda_eld_takes_pcm(eld, sizeof(eld) - 1) && !hda_eld_takes_pcm(eld, 19) && !hda_eld_takes_pcm(eld, 0));
    uint8_t other[sizeof(eld)];
    memcpy(other, eld, sizeof(eld));
    other[24] = 0x15;                                           /* AC-3 only */
    CHECK(!hda_eld_takes_pcm(other, sizeof(other)));
    other[24] = 0x09, other[4] = 0x1f, other[5] = 0xf0;         /* lengths that point past the end */
    CHECK(!hda_eld_takes_pcm(other, sizeof(other)));

    /* no graphics driver, or no monitor: not one verb, and nothing to stop */
    monitor(0x05);
    mon.info_err = -38;
    CHECK(hda_hdmi_start(&h, &c, &fake_gpu, 1, display_cmd, NULL) != 0 && !h.on && !mon.verbs && !mon.disables);
    CHECK(h.gpu_err == -38);
    monitor(0x05);
    mon.enable_err = -19;
    CHECK(hda_hdmi_start(&h, &c, &fake_gpu, 1, display_cmd, NULL) != 0 && !h.on && !mon.verbs && !mon.disables);
    CHECK(h.gpu_err == -19);
    hda_hdmi_stop(&h, &fake_gpu, display_cmd, NULL);
    CHECK(!mon.verbs && !mon.disables);

    /* an HDMI monitor on the first pin: every verb, in order */
    monitor(0x05);
    CHECK(hda_hdmi_start(&h, &c, &fake_gpu, 1, display_cmd, NULL) == 0 && h.on && mon.enabled && !mon.order_wrong && !h.gpu_err);
#define P 0x05
    static const struct sent on[] = {
        { 0x01, 0x705, 0 }, { P, 0x701, 0 }, { 0x02, 0x72d, 1 }, { 0x02, 0x2, 0x0011 }, { 0x02, 0x706, 0x10 },
        { 0x02, 0x70d, 1 }, { P, 0x707, 0x40 },
        { P, 0x734, 0x00 }, { P, 0x734, 0x11 }, { P, 0x734, 0xf2 }, { P, 0x734, 0xf3 }, { P, 0x734, 0xf4 },
        { P, 0x734, 0xf5 }, { P, 0x734, 0xf6 }, { P, 0x734, 0xf7 },
        { P, 0x730, 0 }, { P, 0x731, 0x84 }, { P, 0x731, 0x01 }, { P, 0x731, 0x0a }, { P, 0x731, 0x70 }, { P, 0x731, 0x01 },
        { P, 0x731, 0 }, { P, 0x731, 0 }, { P, 0x731, 0 }, { P, 0x731, 0 }, { P, 0x731, 0 }, { P, 0x731, 0 },
        { P, 0x731, 0 }, { P, 0x731, 0 }, { P, 0x731, 0 }, { P, 0x730, 0 }, { P, 0x732, 0xc0 },
    };
    CHECK(sent_is(on, sizeof(on) / sizeof(on[0])));
    CHECK(!mon.vendor_reg);
    hda_hdmi_stop(&h, &fake_gpu, display_cmd, NULL);
    static const struct sent off[] = { { P, 0x732, 0 }, { 0x02, 0x706, 0 }, { 0x02, 0x70d, 0 }, { P, 0x707, 0 } };
    CHECK(sent_is(off, sizeof(off) / sizeof(off[0])) && !h.on && !mon.enabled && mon.disables == 1);
#undef P

    /* DisplayPort on the last pin, which takes the other converter first; the ELD from the graphics driver; the
     * monitor is reported a little late */
    monitor(0x07);
    mon.hdmi = false, mon.codec_eld = false, mon.present_after = 3;
    CHECK(hda_hdmi_start(&h, &c, &fake_gpu, 1, display_cmd, NULL) == 0 && h.on && mon.slept == 30);
    CHECK(h.path.nid[0] == 0x07 && h.path.nid[1] == 0x03);
    CHECK(nhsent > 18 && hsent[nhsent - 1].verb == 0x732);
    static const uint8_t dp[] = { 0x84, 0x1b, 0x44, 0x01, 0, 0, 0, 0 };
    for (unsigned i = 0; i < sizeof(dp); i++) CHECK(hsent[nhsent - 10 + i].verb == 0x731 && hsent[nhsent - 10 + i].payload == dp[i]);
    hda_hdmi_stop(&h, &fake_gpu, display_cmd, NULL);

    /* no pin reports a monitor (or only the unwired one): sound is turned off again, nothing is written */
    static const unsigned nowhere[] = { 0, 0x06 };
    for (unsigned i = 0; i < 2; i++) {
        monitor(nowhere[i]);
        CHECK(hda_hdmi_start(&h, &c, &fake_gpu, 1, display_cmd, NULL) == HDA_E_NO_PATH && !h.on);
        CHECK(nhsent == 1 && hsent[0].verb == HDA_VERB_SET_POWER && !mon.enabled && mon.disables == 1 && mon.slept == 90);
        nhsent = 0;
    }

    /* Intel's codec: the vendor verb before the move to D0, bit 1 kept; then the pin of the monitor's port,
     * whatever its configuration default says, with the converter it can take */
    struct hda_codec boot;
    monitor(0x06);
    mon.vendor = 0x80862816u, mon.vendor_reg = 0x02, mon.port = 1;
    nodes = intel, nnodes = sizeof(intel) / sizeof(intel[0]);
    widget_count = 3;
    CHECK(hda_codec_read(&boot, display_cmd, NULL) == 0 && boot.nwidgets == 3 && !hda_widget(&boot, 0x06));
    mon.verbs = 0;
    CHECK(hda_hdmi_start(&h, &boot, &fake_gpu, 1, display_cmd, NULL) == 0 && h.on && !mon.order_wrong);
    CHECK(h.path.nid[0] == 0x06 && h.path.nid[1] == 0x05 && mon.vendor_reg == 0x03);
    CHECK(nhsent > 2 && hsent[0].nid == 0x02 && hsent[0].verb == 0x781 && hsent[0].payload == 0x03);
    CHECK(hsent[1].nid == 0x01 && hsent[1].verb == HDA_VERB_SET_POWER);
    hda_hdmi_stop(&h, &fake_gpu, display_cmd, NULL);
    /* a monitor the codec reports on pin 04 while the graphics driver names port 1, and a port there is no pin of */
    for (unsigned port = 1; port < 10; port += 8) {
        monitor(0x04);
        mon.vendor = 0x80862816u, mon.port = (uint8_t)port;
        CHECK(hda_hdmi_start(&h, &boot, &fake_gpu, 1, display_cmd, NULL) == HDA_E_NO_PATH && !mon.enabled);
        CHECK(nhsent == 2);                                     /* the vendor verb and D0, nothing else */
    }
    /* no graphics driver: not even the vendor verb */
    monitor(0x04);
    mon.vendor = 0x80862816u, mon.info_err = -38;
    CHECK(hda_hdmi_start(&h, &boot, &fake_gpu, 1, display_cmd, NULL) != 0 && !mon.verbs && !mon.vendor_reg);
    USE(display, 0x07);

    /* a pin with an amplifier: 0 dB while it plays, muted afterwards */
    monitor(0x05);
    struct node amped[sizeof(display) / sizeof(display[0])];
    memcpy(amped, display, sizeof(display));
    amped[2].caps |= HDA_WCAP_OUT_AMP | HDA_WCAP_AMP_OVERRIDE;
    amped[2].amp_out = 0x80034a4au;                             /* pin 05 */
    nodes = amped;
    CHECK(hda_hdmi_start(&h, &c, &fake_gpu, 1, display_cmd, NULL) == 0);
    CHECK(hsent[6].verb == HDA_VERB_SET_AMP && hsent[6].payload == (HDA_AMP_OUTPUT | HDA_AMP_BOTH | 0x4a));
    nhsent = 0;
    hda_hdmi_stop(&h, &fake_gpu, display_cmd, NULL);
    CHECK(nhsent == 5 && hsent[3].payload == (HDA_AMP_OUTPUT | HDA_AMP_BOTH | HDA_AMP_MUTE));
    nodes = display;

    /* a verb goes unanswered half way: the codec is left quiet and sound off */
    monitor(0x05);
    mon.fail_verb = HDA_VERB_SET_CHAN_SLOT;
    CHECK(hda_hdmi_start(&h, &c, &fake_gpu, 1, display_cmd, NULL) == HDA_E_IO && !h.on && !mon.enabled);
    CHECK(nhsent && hsent[nhsent - 1].verb == 0x707 && hsent[nhsent - 1].payload == 0);
}

/* A MacBook Pro 2015's Cirrus Logic CS4208, cut down: headphone jack and built-in speakers, each on its own
 * converter, and the vendor widget. The speakers' amplifier hangs on GPIO 0. */
static const struct node macbook[] = {
    { 0x02, T(HDA_DAC) | HDA_WCAP_STEREO | HDA_WCAP_FORMAT_OVERRIDE, PCM_OK, 0, 0, 0, 0, { 0 }, false },
    { 0x03, T(HDA_DAC) | HDA_WCAP_STEREO | HDA_WCAP_FORMAT_OVERRIDE, PCM_OK, 0, 0, 0, 0, { 0 }, false },
    { 0x10, T(HDA_PIN) | HDA_WCAP_STEREO | CONN, 0, HDA_PINCAP_OUT | HDA_PINCAP_HEADPHONE | HDA_PINCAP_PRESENCE, 0x002b4020, 0, 1, { 0x02 }, false },
    { 0x12, T(HDA_PIN) | HDA_WCAP_STEREO | CONN, 0, HDA_PINCAP_OUT, 0x90100110, 0, 1, { 0x03 }, false },
    { 0x24, T(HDA_VENDOR), 0, 0, 0, 0, 0, { 0 }, false },
};

static void test_cs4208(void)
{
    struct hda_out o;
    vendor_id = 0x10134208;
    USE(macbook, 0x24);
    CHECK(c.vendor == 0x10134208);
    CHECK(hda_out_plan(&c, &o) == 0 && o.n == 2);                  /* no line-out: the speaker is an output too */
    CHECK(o.out[0].role == HDA_ROLE_HEADPHONE && o.out[0].path.nid[0] == 0x10 && o.out[0].path.nid[1] == 0x02);
    CHECK(o.out[1].role == HDA_ROLE_SPEAKER && o.out[1].path.nid[0] == 0x12 && o.out[1].path.nid[1] == 0x03);
    nsent = 0;
    CHECK(hda_out_setup(&c, &o, 1, fake, NULL) == 0);
    SENT("cs4208 setup",
         { 0x01, 0x705, 0 },
         { 0x24, 0x703, 1 }, { 0x24, 5, 0x33 }, { 0x24, 4, 0x0001 }, { 0x24, 5, 0x34 }, { 0x24, 4, 0x1C01 },
         { 0x01, 0x716, 1 }, { 0x01, 0x717, 1 }, { 0x01, 0x715, 0 },
         { 0x10, 0x707, 0xC0 }, { 0x02, 2, 0x0011 }, { 0x02, 0x706, 0x10 },
         { 0x12, 0x707, 0x40 }, { 0x03, 2, 0x0011 }, { 0x03, 0x706, 0x10 });
    CHECK(hda_out_route(&c, &o, 1u << 1, fake, NULL) == 0);        /* the speakers: their amplifier on */
    SENT("cs4208 speaker", { 0x10, 0x707, 0 }, { 0x12, 0x707, 0x40 }, { 0x01, 0x715, 1 });
    CHECK(hda_out_route(&c, &o, 1u << 0, fake, NULL) == 0);        /* the headphones: the amplifier off */
    SENT("cs4208 headphone", { 0x10, 0x707, 0xC0 }, { 0x12, 0x707, 0 }, { 0x01, 0x715, 0 });
    CHECK(hda_out_route(&c, &o, ~0u, fake, NULL) == 0);            /* nothing known: both */
    SENT("cs4208 both", { 0x10, 0x707, 0xC0 }, { 0x12, 0x707, 0x40 }, { 0x01, 0x715, 1 });
    CHECK(hda_out_off(&c, &o, fake, NULL) == 0);
    SENT("cs4208 off", { 0x01, 0x715, 0 }, { 0x10, 0x707, 0 }, { 0x02, 0x706, 0 }, { 0x12, 0x707, 0 }, { 0x03, 0x706, 0 });

    /* the same layout from another maker: no GPIO, no coefficient */
    vendor_id = 0x12345678;
    USE(macbook, 0x24);
    CHECK(hda_out_plan(&c, &o) == 0 && o.n == 2 && o.out[1].role == HDA_ROLE_SPEAKER);
    nsent = 0;
    CHECK(hda_out_setup(&c, &o, 1, fake, NULL) == 0);
    SENT("speaker setup",
         { 0x01, 0x705, 0 },
         { 0x10, 0x707, 0xC0 }, { 0x02, 2, 0x0011 }, { 0x02, 0x706, 0x10 },
         { 0x12, 0x707, 0x40 }, { 0x03, 2, 0x0011 }, { 0x03, 0x706, 0x10 });
    CHECK(hda_out_route(&c, &o, 1u << 1, fake, NULL) == 0);
    SENT("speaker route", { 0x10, 0x707, 0 }, { 0x12, 0x707, 0x40 });
}

/* The same machine's inputs: the built-in digital microphone (pin 1c, converter 09) and the jack's (pin 18, here
 * on a converter with a connection to choose). Pin configurations and capabilities are those the machine reports. */
static const struct node macbook_mic[] = {
    { 0x06, T(HDA_ADC) | HDA_WCAP_STEREO | HDA_WCAP_IN_AMP | HDA_WCAP_FORMAT_OVERRIDE | CONN, PCM_OK, 0, 0, 0, 2, { 0x15, 0x18 }, false },
    { 0x09, T(HDA_ADC) | HDA_WCAP_STEREO | HDA_WCAP_IN_AMP | HDA_WCAP_FORMAT_OVERRIDE | CONN, PCM_OK, 0, 0, 0, 1, { 0x1c }, false },
    { 0x15, T(HDA_PIN) | HDA_WCAP_STEREO, 0, HDA_PINCAP_IN, 0x400000f0, 0, 0, { 0 }, false },
    { 0x18, T(HDA_PIN) | HDA_WCAP_IN_AMP, 0, 0x1724, 0x00ab9040, 0, 0, { 0 }, false },
    { 0x1c, T(HDA_PIN) | HDA_WCAP_STEREO | HDA_WCAP_IN_AMP, 0, 0x20, 0x90a60100, 0, 0, { 0 }, false },
    { 0x24, T(HDA_VENDOR), 0, 0, 0, 0, 0, { 0 }, false },
};

static void test_input(void)
{
    struct hda_in in;
    vendor_id = 0x10134208;
    USE(macbook_mic, 0x24);
    nsent = 0;
    CHECK(hda_in_plan(&c, &in) == 0 && in.role == HDA_ROLE_MIC && !in.mono);   /* the built-in one, not the jack */
    CHECK(in.path.n == 2 && in.path.nid[0] == 0x09 && in.path.nid[1] == 0x1c);
    CHECK(nsent == 0);
    CHECK(hda_in_setup(&c, &in, 2, fake, NULL) == 0);
    SENT("mic setup",                                       /* no GPIO: the speakers may be playing */
         { 0x01, 0x705, 0 },
         { 0x24, 0x703, 1 }, { 0x24, 5, 0x33 }, { 0x24, 4, 0x0001 }, { 0x24, 5, 0x34 }, { 0x24, 4, 0x1C01 },
         { 0x1c, 0x707, 0x20 },                             /* a digital microphone: no bias */
         { 0x09, 3, 0x7017 }, { 0x1c, 3, 0x7002 },          /* 0 dB; on the pin that is step 2 */
         { 0x09, 2, 0x0011 }, { 0x09, 0x706, 0x20 });
    CHECK(hda_in_off(&c, &in, fake, NULL) == 0);
    SENT("mic off", { 0x09, 3, 0x7080 }, { 0x1c, 3, 0x7080 }, { 0x1c, 0x707, 0 }, { 0x09, 0x706, 0 });

    /* the desktop board: a jack, with a bias voltage where the pin has one */
    vendor_id = 0x10ec0897;
    static const struct node jack[] = {
        { 0x08, T(HDA_ADC) | HDA_WCAP_STEREO | HDA_WCAP_IN_AMP | HDA_WCAP_FORMAT_OVERRIDE | CONN, PCM_OK, 0, 0, 0, 1, { 0x23 }, false },
        { 0x18, T(HDA_PIN) | HDA_WCAP_STEREO, 0, HDA_PINCAP_IN | HDA_PINCAP_VREF80, 0x01a19030, 0, 0, { 0 }, false },
        { 0x1a, T(HDA_PIN) | HDA_WCAP_STEREO, 0, HDA_PINCAP_IN, 0x0181303f, 0, 0, { 0 }, false },
        { 0x23, T(HDA_MIXER) | HDA_WCAP_STEREO | HDA_WCAP_IN_AMP | CONN, 0, 0, 0, 0, 2, { 0x1a, 0x18 }, false },
    };
    USE(jack, 0x23);
    CHECK(hda_in_plan(&c, &in) == 0 && in.role == HDA_ROLE_MIC && in.path.n == 3 && in.path.sel[1] == 1);
    nsent = 0;
    CHECK(hda_in_setup(&c, &in, 2, fake, NULL) == 0);
    SENT("jack setup",
         { 0x01, 0x705, 0 },
         { 0x23, 3, 0x7080 },                               /* line-in stays out of the mix */
         { 0x18, 0x707, 0x24 },
         { 0x08, 3, 0x7017 }, { 0x23, 3, 0x7117 },
         { 0x08, 2, 0x0011 }, { 0x08, 0x706, 0x20 });

    /* a playback codec has nothing to record from */
    static const struct node outputs[] = {
        { 0x02, T(HDA_DAC) | HDA_WCAP_STEREO | HDA_WCAP_FORMAT_OVERRIDE, PCM_OK, 0, 0, 0, 0, { 0 }, false },
    };
    USE(outputs, 0x02);
    CHECK(hda_in_plan(&c, &in) == HDA_E_NO_PATH);
}

/* Recording reads periods in the order the hardware filled them, one behind it */
static void test_ring_take(void)
{
    struct hda_ring r;
    uint64_t first;
    unsigned slot;
    hda_ring_reset(&r, 8, 100);
    r.next = 0;
    CHECK(!hda_ring_take(&r, &slot));
    hda_ring_advance(&r, 150, 5000, &first);
    CHECK(!hda_ring_take(&r, &slot));                       /* period 0 has only just been passed */
    hda_ring_advance(&r, 320, 5000, &first);
    CHECK(hda_ring_take(&r, &slot) && slot == 0);
    CHECK(hda_ring_take(&r, &slot) && slot == 1 && !hda_ring_take(&r, &slot));
    hda_ring_advance(&r, 0, 40000, &first);                 /* now 8: periods 2 to 7 are still there */
    CHECK(hda_ring_take(&r, &slot) && slot == 2);
    hda_ring_advance(&r, 100, 90000, &first);               /* too long to follow: only the newest */
    CHECK(hda_ring_take(&r, &slot) && slot == (unsigned)((r.played / 100 - 2) % 8) && !hda_ring_take(&r, &slot));
}

/* Exclusive outputs and jack sense, on the desktop board's codec */
static void test_route_pins(void)
{
    struct hda_out o;
    USE(realtek, 0x1b);
    CHECK(hda_out_plan(&c, &o) == 0 && o.n == 2);
    nsent = 0;
    CHECK(hda_out_route(&c, &o, 1u << 1, fake, NULL) == 0);     /* the headphones alone */
    CHECK(nsent == 2 && sent[0].nid == 0x14 && sent[0].verb == HDA_VERB_SET_PIN_CTL && sent[0].payload == 0
          && sent[1].nid == 0x1b && sent[1].payload == (HDA_PINCTL_OUT | HDA_PINCTL_HEADPHONE));
    nsent = 0;
    CHECK(hda_out_route(&c, &o, ~0u, fake, NULL) == 0 && nsent == 2 && sent[0].payload == HDA_PINCTL_OUT);
    nsent = 0;

    /* a jack that cannot tell counts as plugged, with no verb sent */
    calls = 0;
    CHECK(hda_out_plugged(&c, &o, 0, fake, NULL) && !calls);

    /* one that can, and wants to be asked first; the made-up codec answers 0: empty */
    for (unsigned i = 0; i < c.nwidgets; i++)
        if (c.widget[i].nid == 0x14) c.widget[i].pin_caps |= HDA_PINCAP_PRESENCE | HDA_PINCAP_TRIGGER;
    calls = 0;
    CHECK(!hda_out_plugged(&c, &o, 0, fake, NULL) && calls == 2);
    CHECK(nsent == 1 && sent[0].nid == 0x14 && sent[0].verb == HDA_VERB_SET_PIN_SENSE);
    nsent = 0;
    calls = 0, fail_at = 1;
    CHECK(hda_out_plugged(&c, &o, 0, fake, NULL));              /* no answer: not known to be empty */
    fail_at = -1;
    nsent = 0;
}

/* A made-up disk and clock for the switch */
static struct { bool enabled, marker; int write_fails; uint32_t now; unsigned writes; } sw;
static bool sw_enabled(void) { return sw.enabled; }
static void sw_disable(void) { CHECK(sw.marker); sw.enabled = false; }      /* off is saved while the marker is there */
static bool sw_exists(void) { return sw.marker; }
static int  sw_write(void) { if (sw.write_fails) return -1; sw.marker = true; sw.writes++; return 0; }
static void sw_remove(void) { sw.marker = false; }
static uint32_t sw_now(void) { return sw.now; }
static const struct hda_guard_ops sw_ops = { sw_enabled, sw_disable, sw_exists, sw_write, sw_remove, sw_now };

static void test_guard(void)
{
    struct hda_watch w = { 0 };
    CHECK(hda_watch_changed(&w, -38));                          /* the first look, whatever it says */
    CHECK(!hda_watch_changed(&w, -38) && !hda_watch_changed(&w, -5));
    CHECK(hda_watch_changed(&w, 1) && !hda_watch_changed(&w, 1));
    CHECK(!hda_watch_changed(&w, -5) && w.connected == 1);      /* not known is no change */
    CHECK(hda_watch_changed(&w, 0) && hda_watch_changed(&w, 1));

    bool tripped;
    struct hda_guard g = { 0 };
    sw.enabled = true;
    CHECK(hda_guard_allows(&g, &sw_ops, &tripped) && !tripped);
    CHECK(hda_guard_arm(&g, &sw_ops) && sw.marker && hda_guard_arm(&g, &sw_ops) && sw.writes == 1);
    sw.now += HDA_GUARD_PROVEN_MS - 1;
    hda_guard_tick(&g, &sw_ops);
    CHECK(sw.marker);
    sw.now += 1;
    hda_guard_tick(&g, &sw_ops);
    CHECK(!sw.marker && hda_guard_arm(&g, &sw_ops) && !sw.marker && sw.writes == 1);   /* once a boot */

    struct hda_guard off = { 0 };                               /* turned off again before that: no marker stays */
    CHECK(hda_guard_allows(&off, &sw_ops, &tripped) && hda_guard_arm(&off, &sw_ops));
    hda_guard_done(&off, &sw_ops);
    CHECK(!sw.marker);

    struct hda_guard hang = { 0 };                              /* a boot that hung: the next one finds the marker */
    sw.marker = true;
    CHECK(!hda_guard_allows(&hang, &sw_ops, &tripped) && tripped && !sw.marker && !sw.enabled);
    CHECK(!hda_guard_allows(&hang, &sw_ops, &tripped) && !tripped);
    sw.enabled = true;                                          /* the monitor was chosen */
    CHECK(hda_guard_allows(&hang, &sw_ops, &tripped));

    struct hda_guard read = { 0 };                              /* a read of the monitor: marked while it runs */
    CHECK(hda_guard_allows(&read, &sw_ops, &tripped) && hda_guard_before_read(&read, &sw_ops) && sw.marker);
    hda_guard_after_read(&read, &sw_ops);
    CHECK(!sw.marker);
    CHECK(hda_guard_arm(&read, &sw_ops) && hda_guard_before_read(&read, &sw_ops));
    hda_guard_after_read(&read, &sw_ops);
    CHECK(sw.marker);                                           /* sound is being tried: its marker stays */
    hda_guard_done(&read, &sw_ops);

    struct hda_guard nodisk = { 0 };
    sw.write_fails = 1;
    CHECK(hda_guard_allows(&nodisk, &sw_ops, &tripped) && !hda_guard_arm(&nodisk, &sw_ops) && !sw.marker);
    CHECK(!hda_guard_before_read(&nodisk, &sw_ops));
    sw.write_fails = 0;
}

/* The reads of a monitor that answers late, or never */
static int read_result, reads;
static int fake_read(void) { CHECK(sw.marker); reads++; return read_result; }

static void test_reader(void)
{
    bool tripped;
    struct hda_guard g = { 0 };
    struct hda_reader r = { 0 };
    sw.enabled = true, sw.marker = false, sw.write_fails = 0, sw.now = 1000;
    CHECK(hda_guard_allows(&g, &sw_ops, &tripped));
    read_result = -5, reads = 0;
    hda_reader_look(&r, &g, &sw_ops, 1, fake_read);             /* plugged, does not answer */
    CHECK(reads == 1 && r.again && !r.read && sw.marker);
    sw.now += 2000;
    hda_reader_look(&r, &g, &sw_ops, 1, fake_read);
    CHECK(reads == 2 && sw.marker);
    read_result = 0;
    sw.now += 3000;
    hda_reader_look(&r, &g, &sw_ops, 1, fake_read);             /* now it does */
    CHECK(reads == 3 && !r.again && r.read && !sw.marker);
    hda_reader_look(&r, &g, &sw_ops, 1, fake_read);
    CHECK(reads == 3);

    read_result = -5, reads = 0;                                /* never answers: asked for a while, then no more */
    hda_reader_look(&r, &g, &sw_ops, 0, fake_read);
    CHECK(reads == 0 && !r.read && !sw.marker);
    for (unsigned t = 0; t <= HDA_READ_AGAIN_MS + 2000; t += 500, sw.now += 500)
        hda_reader_look(&r, &g, &sw_ops, 1, fake_read);
    CHECK(reads == HDA_READ_AGAIN_MS / 500 && !r.again && !sw.marker);

    read_result = -38, reads = 0;                               /* no graphics driver: once */
    struct hda_reader none = { 0 };
    hda_reader_look(&none, &g, &sw_ops, -38, fake_read);
    hda_reader_look(&none, &g, &sw_ops, -38, fake_read);
    CHECK(reads == 1 && !none.again && !sw.marker);

    read_result = -5;                                           /* stopped while asking: no marker stays */
    hda_reader_look(&none, &g, &sw_ops, 1, fake_read);
    CHECK(sw.marker);
    hda_reader_stop(&none, &g, &sw_ops);
    CHECK(!sw.marker && !none.again);
}

static void test_policy(void)
{
    CHECK(hda_supported(0x8086, 0x43c8, 0x04, 0x03));       /* the PC */
    CHECK(hda_supported(0x8086, 0x293e, 0x04, 0x03));       /* QEMU */
    CHECK(hda_supported(0x8086, 0x9ca0, 0x04, 0x03));       /* the MacBook Pro 2015 */
    CHECK(!hda_supported(0x8086, 0x160c, 0x04, 0x03));      /* its graphics unit's HDMI sound function */
    CHECK(sizeof(hda_devices) / sizeof(hda_devices[0]) == HDA_DEVICES);
    CHECK(!hda_supported(0x8086, 0x43c8, 0x04, 0x01));      /* another class */
    CHECK(!hda_supported(0x8086, 0x43c8, 0x03, 0x00));
    CHECK(!hda_supported(0x8086, 0x2668, 0x04, 0x03));      /* any other Intel controller */
    CHECK(!hda_supported(0x10de, 0x2291, 0x04, 0x03));      /* a graphics card's sound function */
    CHECK(!hda_supported(0x1022, 0x43c8, 0x04, 0x03));
    CHECK(hda_dma_allowed(IOMMU_OFF) && !hda_dma_allowed(IOMMU_ON) && !hda_dma_allowed(IOMMU_UNKNOWN));
}

int main(void)
{
    test_read();
    test_paths();
    test_errors();
    test_read();                /* the desktop codec again, for what follows */
    test_display();
    test_hdmi();
    test_guard();
    test_reader();
    test_output();
    test_route_pins();
    test_cs4208();
    test_input();
    test_ring();
    test_ring_take();
    test_policy();
    test_path_text();
    printf("hda: %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
