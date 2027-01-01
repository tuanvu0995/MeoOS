/* Intel High Definition Audio, the codec side without hardware: read a codec's widget graph and find the
 * way from a jack to a converter. Written from Intel's "High Definition Audio Specification" (verbs and
 * parameters of chapter 7). No kernel dependency: the caller supplies the function that sends a verb to the
 * codec and returns the response, so the same code runs against a made-up codec in tests/host/test_hda.c.
 *
 * Used by the controller driver (hda.c) and by the output programming (hda_out.c). Built only with AUDIO=1.
 *
 * Terms: a codec is a tree of nodes with a node id (nid). The audio function group holds widgets: converters
 * (DAC, ADC), mixers, selectors and pin complexes (the jacks). Every widget lists the widgets it can take
 * its signal from (its connection list), so the graph is walked from where the signal ends to where it
 * starts: from an output pin to a DAC, and from an ADC to an input pin. */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define HDA_MAX_WIDGETS     48      /* widgets of one audio function group that are kept */
#define HDA_MAX_CONNS       16      /* connection list entries kept per widget */
#define HDA_PATH_MAX        6       /* widgets on a path, both ends included */

/* Verbs and parameter numbers. A verb above 0xF has an 8-bit payload; SET_FORMAT, SET_AMP (and their GET
 * forms) and the coefficient verbs are 4-bit verbs with a 16-bit payload. These are all the verbs the driver
 * knows: it never writes a configuration default; GPIOs and processing coefficients only on the one codec that
 * needs them (hda_out.c, CS4208), and no vendor's own verb but the one of hda_hdmi.c. */
#define HDA_VERB_SET_FORMAT     0x2     /* payload: stream format */
#define HDA_VERB_SET_AMP        0x3     /* payload: HDA_AMP_* */
#define HDA_VERB_SET_PROC_COEF  0x4     /* payload: the value of the coefficient chosen by SET_COEF_INDEX */
#define HDA_VERB_SET_COEF_INDEX 0x5
#define HDA_VERB_GET_FORMAT     0xA
#define HDA_VERB_SET_CONN_SEL   0x701
#define HDA_VERB_SET_DIGI_CONVERT 0x70D /* a digital converter; payload: HDA_DIGI_ENABLE */
#define HDA_VERB_SET_CHAN_COUNT 0x72D   /* a digital converter; payload: channels - 1 */
#define HDA_VERB_SET_DIP_INDEX  0x730   /* a display pin's data island packets: packet << 5 | byte */
#define HDA_VERB_SET_DIP_DATA   0x731   /* one byte of the packet */
#define HDA_VERB_SET_DIP_XMIT   0x732   /* payload: HDA_DIP_XMIT_BEST, or 0 to stop sending it */
#define HDA_VERB_SET_CHAN_SLOT  0x734   /* payload: channel << 4 | slot of the link; channel 0xF: none */
#define HDA_VERB_SET_POWER      0x705   /* payload: power state, 0 is D0 */
#define HDA_VERB_SET_STREAM     0x706   /* payload: stream tag << 4 | first channel */
#define HDA_VERB_SET_PIN_CTL    0x707
#define HDA_VERB_SET_PROC_STATE 0x703   /* payload 1: processing on */
#define HDA_VERB_SET_GPIO_DATA  0x715   /* the function group's GPIO lines, one bit each */
#define HDA_VERB_SET_GPIO_MASK  0x716
#define HDA_VERB_SET_GPIO_DIR   0x717   /* bit set: an output */
#define HDA_VERB_SET_EAPD       0x70C
#define HDA_VERB_GET_POWER      0xF05
#define HDA_VERB_GET_STREAM     0xF06
#define HDA_VERB_SET_PIN_SENSE  0x709   /* measure now: for a pin whose capabilities ask for it */
#define HDA_VERB_GET_PIN_SENSE  0xF09   /* bit 31: something is plugged in, bit 30: the ELD is valid */
#define HDA_VERB_GET_EAPD       0xF0C
#define HDA_VERB_GET_DIP_SIZE   0xF2E   /* payload 8: size of the ELD in bytes */
#define HDA_VERB_GET_ELD        0xF2F   /* payload: byte index; bit 31: valid, low byte: the data */

#define HDA_AMP_OUTPUT          0x8000  /* SET_AMP: the output amplifier ... */
#define HDA_AMP_INPUT           0x4000  /* ... or an input amplifier, */
#define HDA_AMP_BOTH            0x3000  /* left and right, */
#define HDA_AMP_INDEX(i)        ((unsigned)(i) << 8)    /* which input, */
#define HDA_AMP_MUTE            0x80    /* mute, and the gain step in bits 6:0 */

#define HDA_PINCTL_OUT          0x40
#define HDA_PINCTL_IN           0x20
#define HDA_PINCTL_VREF50       0x01
#define HDA_PINCTL_VREF80       0x04
#define HDA_DIGI_ENABLE         0x01
#define HDA_DIP_XMIT_BEST       0xC0    /* sent with every frame there is room in */
#define HDA_PINCTL_HEADPHONE    0x80
#define HDA_EAPD_ON             0x02
#define HDA_FORMAT_48K_16_2     0x0011  /* 48 kHz, 16 bits, 2 channels */
#define HDA_VERB_GET_PARAM      0xF00
#define HDA_VERB_GET_CONN       0xF02   /* payload: index of the first entry wanted */
#define HDA_VERB_GET_CONFIG     0xF1C   /* a pin's configuration default */
#define HDA_PAR_VENDOR          0x00
#define HDA_PAR_NODE_COUNT      0x04    /* first sub-node in bits 23:16, how many in bits 7:0 */
#define HDA_PAR_FG_TYPE         0x05    /* low byte 1: audio function group */
#define HDA_PAR_WIDGET_CAPS     0x09
#define HDA_PAR_PCM             0x0A    /* rates in bits 11:0, sample sizes in bits 20:16 */
#define HDA_PAR_PIN_CAPS        0x0C
#define HDA_PAR_AMP_IN          0x0D
#define HDA_PAR_CONN_LEN        0x0E    /* length in bits 6:0, bit 7: entries are 16 bits wide */
#define HDA_PAR_AMP_OUT         0x12

/* widget capabilities */
#define HDA_WCAP_STEREO         (1u << 0)
#define HDA_WCAP_IN_AMP         (1u << 1)
#define HDA_WCAP_OUT_AMP        (1u << 2)
#define HDA_WCAP_AMP_OVERRIDE   (1u << 3)   /* has amplifier parameters of its own */
#define HDA_WCAP_FORMAT_OVERRIDE (1u << 4)  /* has PCM parameters of its own */
#define HDA_WCAP_CONN_LIST      (1u << 8)
#define HDA_WCAP_DIGITAL        (1u << 9)
#define HDA_WCAP_POWER          (1u << 10)  /* has its own power state */
#define HDA_WCAP_TYPE(caps)     (((caps) >> 20) & 0xF)
enum hda_type { HDA_DAC = 0, HDA_ADC = 1, HDA_MIXER = 2, HDA_SELECTOR = 3, HDA_PIN = 4, HDA_POWER = 5,
                HDA_VOLUME_KNOB = 6, HDA_BEEP = 7, HDA_VENDOR = 0xF };

#define HDA_PINCAP_TRIGGER      (1u << 1)   /* the presence bit is measured only when asked */
#define HDA_PINCAP_PRESENCE     (1u << 2)   /* can tell whether something is plugged in */
#define HDA_PINCAP_HEADPHONE    (1u << 3)   /* can drive headphones */
#define HDA_PINCAP_OUT          (1u << 4)
#define HDA_PINCAP_IN           (1u << 5)
#define HDA_PINCAP_HDMI         (1u << 7)
#define HDA_PINCAP_VREF50       (1u << 9)   /* can feed a microphone with 50 % ... */
#define HDA_PINCAP_VREF80       (1u << 12)  /* ... or 80 % of the supply */
#define HDA_PINCAP_EAPD         (1u << 16)  /* controls an external amplifier's power-down line */
#define HDA_PINCAP_DP           (1u << 24)  /* DisplayPort */
#define HDA_PCM_48K             (1u << 6)   /* HDA_PAR_PCM: 48 kHz */
#define HDA_PCM_16BIT           (1u << 17)  /* ... and 16-bit samples */

/* a pin's configuration default: what the board maker says is wired to it */
#define HDA_CFG_CONNECTIVITY(c) ((c) >> 30)             /* 0 jack, 1 nothing, 2 fixed (built in), 3 both */
#define HDA_CFG_LOCATION(c)     (((c) >> 24) & 0x3F)    /* low 4 bits: 1 rear, 2 front, 3 left, 4 right, 5 top */
#define HDA_CFG_DEVICE(c)       (((c) >> 20) & 0xF)
#define HDA_CFG_ASSOCIATION(c)  (((c) >> 4) & 0xF)
#define HDA_CFG_SEQUENCE(c)     ((c) & 0xF)
enum hda_device { HDA_DEV_LINE_OUT = 0x0, HDA_DEV_SPEAKER = 0x1, HDA_DEV_HP_OUT = 0x2, HDA_DEV_CD = 0x3,
                  HDA_DEV_SPDIF_OUT = 0x4, HDA_DEV_LINE_IN = 0x8, HDA_DEV_AUX = 0x9, HDA_DEV_MIC_IN = 0xA };

#define HDA_E_IO        (-1)        /* the codec did not answer a verb */
#define HDA_E_NO_AUDIO  (-2)        /* no audio function group */
#define HDA_E_NO_PATH   (-3)        /* no jack of that kind, or no way from it to a usable converter */

/* Send one verb to node 'nid' and store the response. Returns 0, or a negative value if the codec did not
 * answer. */
typedef int (*hda_cmd_fn)(void *ctx, unsigned nid, unsigned verb, unsigned payload, uint32_t *response);

struct hda_widget {
    uint8_t  nid, type, nconn;
    bool     conn_cut;              /* the connection list was longer than HDA_MAX_CONNS */
    uint8_t  conn[HDA_MAX_CONNS];   /* nids this widget can take its signal from, in the codec's order */
    uint32_t caps;                  /* HDA_PAR_WIDGET_CAPS */
    uint32_t pcm;                   /* converters: HDA_PAR_PCM (its own, or the function group's) */
    uint32_t pin_caps, config;      /* pins: capabilities and configuration default */
    uint32_t amp_in, amp_out;       /* amplifier parameters where the widget has that amplifier, else 0 */
};

struct hda_codec {
    uint32_t vendor;                /* vendor id in the high half, device id in the low half */
    uint8_t  afg;                   /* nid of the audio function group */
    uint8_t  nwidgets;
    bool     cut;                   /* the group has more than HDA_MAX_WIDGETS widgets: the rest was not read */
    struct hda_widget widget[HDA_MAX_WIDGETS];
};

/* What a path is for */
enum hda_role { HDA_ROLE_LINE_OUT, HDA_ROLE_HEADPHONE, HDA_ROLE_SPEAKER, HDA_ROLE_MIC, HDA_ROLE_LINE_IN };

/* nid[0] is where the signal ends (the pin for an output, the ADC for an input) and nid[n-1] where it
 * starts (the DAC, or the input pin). To get from nid[i+1] into nid[i], entry sel[i] of nid[i]'s connection
 * list is the one to use: select it on a selector or pin, unmute that input on a mixer. */
struct hda_path {
    uint8_t n;
    uint8_t nid[HDA_PATH_MAX];
    uint8_t sel[HDA_PATH_MAX - 1];
};

#define HDA_PATH_TEXT       320     /* room for hda_path_text() of the longest path */

/* One log line for a path: "<role>: 14 (gain 74) <- 0c (in 0 gain 31) <- 02 ...". Never writes past 'n' bytes
 * (at least 1); a line that does not fit is cut. */
void hda_path_text(const struct hda_codec *c, const struct hda_path *p, const char *role, char *buf, size_t n);
/* Read the codec's first audio function group. Returns 0 or HDA_E_*. */
int  hda_codec_read(struct hda_codec *c, hda_cmd_fn cmd, void *ctx);
const struct hda_widget *hda_widget(const struct hda_codec *c, unsigned nid);     /* NULL if not read */
/* The pin for a role: connected, of that kind, analog, able to drive that direction. Front comes first for
 * a headphone and the built-in one for a microphone, otherwise the lowest association and sequence (the front pair of a multi-channel output).
 * 'nth' (0, 1, ...) walks through the candidates in that order. Returns the nid, or 0 if there is none. */
unsigned hda_find_pin(const struct hda_codec *c, enum hda_role role, unsigned nth);
/* The path for a role through analog widgets to a converter that does 48 kHz 16-bit: tries each candidate
 * pin in order until one has a path. Returns 0 or HDA_E_NO_PATH. */
int  hda_find_path(const struct hda_codec *c, enum hda_role role, struct hda_path *path);
/* The same for a digital output (HDMI, DisplayPort, S/PDIF): the nth (0, 1, ...) digital pin in node order that
 * has a way to a digital converter doing 48 kHz 16-bit. Returns 0 or HDA_E_NO_PATH. Nothing plays through such
 * a path yet. */
int  hda_find_digital_path(const struct hda_codec *c, unsigned nth, struct hda_path *path);
/* The same from one given pin, whatever its configuration default says is wired: for a caller that knows where
 * the monitor is. */
int  hda_digital_path_of(const struct hda_codec *c, unsigned pin, struct hda_path *path);
