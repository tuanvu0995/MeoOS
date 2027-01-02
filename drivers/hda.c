/* Intel High Definition Audio: a sound device for the audio layer (include/snddev.h), playback and recording. Written
 * from Intel's "High Definition Audio Specification".
 * QEMU: -device ich9-intel-hda -device hda-duplex,audiodev=a0 -audiodev <backend>,id=a0
 *
 * Built only with "make AUDIO=1". Tested in QEMU (amd64) by tools/audio-qemu-test.py and on the speakers of a
 * MacBook Pro 13" Early 2015; not on the PC (docs/system/audio-design.md, "Intel HDA").
 *
 * Only the controllers on a short list are taken (hda_policy.c), and only where no IOMMU stands between them and
 * memory. A graphics card's HDMI sound function is never touched. Of the codecs behind the
 * controller, the first with an analog output plays. A display codec (HDMI, DisplayPort) is only read here, for the
 * log; it plays too where the graphics driver turns sound on for a monitor (hda_hdmi.h). The same codec records
 * where it has a microphone or line-in (hda_in.h). No jack detection; the only vendor's own verbs are the one hda_hdmi.c sends and the CS4208's (hda_out.c).
 *
 * This file finds the hardware and writes the log block that has to be enough to debug a first run over SSH. */
#include "igd_audio.h"
#include "hda_hw.h"
#include "driver.h"
#include "hda_policy.h"

#define ELD_MAX     96              /* bytes of a monitor's ELD that are logged */

struct hda_dev hda;

/* The first controller on the list (hda_supported). Other Intel audio functions are named in the log, so that
 * the id of an unsupported one can be read without a shell. */
static const struct pci_dev *find(void)
{
    for (unsigned i = 0; i < pci_count(); i++) {
        const struct pci_dev *d = pci_get(i);
        if (hda_supported(d->vendor, d->device, d->class, d->subclass)) return d;
        if (d->vendor == 0x8086 && d->class == 0x04)
            kprintf("[hda] unsupported Intel audio function 8086:%04x class %02x%02x at %02x:%02x.%u\n", d->device,
                    d->class, d->subclass, d->bus, PCI_DEV(d), PCI_FN(d));
    }
    return NULL;
}

/* A device left in a low power state does not decode its registers */
static void power_on(const struct pci_dev *d)
{
    unsigned cap = pci_find_cap(d, 0x01, 0);
    if (!cap) return;
    uint16_t pmcsr = pci_cfg_r16(d, cap + 4);
    if (!(pmcsr & 3)) return;
    pci_cfg_w16(d, cap + 4, (uint16_t)(pmcsr & ~0x8003u));     /* D0; do not clear the wake status */
    task_sleep(10);
}

/* "No Snoop" lets the device's transfers bypass the caches, which dma_alloc() memory lives in: it then plays stale
 * data (static, clicks after a stop). Apple's firmware leaves it on (MacBookPro12,1). */
static void keep_coherent(const struct pci_dev *d)
{
    unsigned cap = pci_find_cap(d, 0x10, 0);
    unsigned at = cap ? cap + 8 : d->vendor == 0x8086 ? 0x78 : 0;  /* Intel PCH without the capability: DEVC (Linux INTEL_HDA_DEVC) */
    if (!at) return;
    uint16_t control = pci_cfg_r16(d, at);
    kprintf("[hda] device control at %02x: %04x%s\n", at, control, control & (1u << 11) ? ", no snoop turned off" : "");
    if (control & (1u << 11)) pci_cfg_w16(d, at, (uint16_t)(control & ~(1u << 11)));
}

/* The stop hook (pci.h): no sleeping, no lock */
static bool stop(const struct pci_dev *d)
{
    (void)d;
    bool stopped = hda_ctl_halt();
    igd_audio_halt();                           /* the graphics side of a monitor's sound, after the stream */
    return stopped;
}

/* ---- the log ---- */
static void log_pins(const struct hda_codec *c)
{
    for (unsigned i = 0; i < c->nwidgets; i++) {
        const struct hda_widget *w = &c->widget[i];
        if (w->type != HDA_PIN) continue;
        kprintf("[hda]   pin %02x config %08x caps %08x\n", w->nid, (unsigned)w->config, (unsigned)w->pin_caps);
    }
}

static uint32_t get(unsigned cad, unsigned nid, unsigned verb, unsigned payload)
{
    uint32_t resp = 0;
    hda_verb(&cad, nid, verb, payload, &resp);
    return resp;
}

/* What a display codec says about itself and the monitors behind it. GET verbs only: nothing here changes the
 * sound or the picture. */
static void log_display(unsigned cad, const struct hda_codec *c)
{
    struct hda_path path;
    for (unsigned i = 0; i < c->nwidgets; i++) {
        const struct hda_widget *w = &c->widget[i];
        if (w->type == HDA_DAC)
            kprintf("[hda]   converter %02x caps %08x pcm %08x stream %02x format %04x\n", w->nid, (unsigned)w->caps,
                    (unsigned)w->pcm, (unsigned)get(cad, w->nid, HDA_VERB_GET_STREAM, 0),
                    (unsigned)get(cad, w->nid, HDA_VERB_GET_FORMAT, 0));
        if (w->type != HDA_PIN) continue;
        uint32_t sense = get(cad, w->nid, HDA_VERB_GET_PIN_SENSE, 0);
        unsigned size = get(cad, w->nid, HDA_VERB_GET_DIP_SIZE, 8) & 0xFF;
        kprintf("[hda]   pin %02x sense %08x: %s, ELD %s, %u bytes\n", w->nid, (unsigned)sense,
                sense >> 31 ? "present" : "nothing", sense & (1u << 30) ? "valid" : "not valid", size);
        if (!(sense & (1u << 30)) || !size) continue;
        char hex[2 * ELD_MAX + 1];
        unsigned n = size < ELD_MAX ? size : ELD_MAX;
        for (unsigned k = 0; k < n; k++)
            ksnprintf(hex + 2 * k, 3, "%02x", (unsigned)(get(cad, w->nid, HDA_VERB_GET_ELD, k) & 0xFF));
        kprintf("[hda]   pin %02x ELD %s\n", w->nid, hex);
    }
    for (unsigned n = 0; !hda_find_digital_path(c, n, &path); n++)
        kprintf("[hda]   digital path: pin %02x from converter %02x (not used yet)\n", path.nid[0], path.nid[path.n - 1]);
}

static void log_outputs(void)
{
    static const char *const roles[] = { "line-out", "headphone", "speaker" };
    for (unsigned i = 0; i < hda.out.n; i++) {
        const struct hda_path *p = &hda.out.out[i].path;
        char line[HDA_PATH_TEXT];
        hda_path_text(&hda.codec, p, roles[hda.out.out[i].role], line, sizeof(line));
        kprintf("[hda] codec %u %s\n", hda.cad, line);
    }
}

/* The converters that record and what each can listen to, then the choice: enough to debug a silent microphone */
static void log_input(void)
{
    const struct hda_codec *c = &hda.codec;
    for (unsigned i = 0; i < c->nwidgets; i++) {
        const struct hda_widget *w = &c->widget[i];
        if (w->type != HDA_ADC) continue;
        char from[3 * HDA_MAX_CONNS + 1] = "";
        for (unsigned k = 0; k < w->nconn; k++) ksnprintf(from + 3 * k, 4, " %02x", w->conn[k]);
        kprintf("[hda]   adc %02x caps %08x pcm %08x amp %08x from%s\n", w->nid, (unsigned)w->caps, (unsigned)w->pcm,
                (unsigned)w->amp_in, from);
    }
    if (!hda.has_input) {
        kprintf("[hda] no way from a microphone or line-in to a converter: no recording\n");
        return;
    }
    char line[HDA_PATH_TEXT];
    hda_path_text(c, &hda.in.path, hda.in.role == HDA_ROLE_MIC ? "microphone" : "line-in", line, sizeof(line));
    kprintf("[hda] codec %u %s%s\n", hda.cad, line, hda.in.mono ? " (mono)" : "");
}

static bool has_display_pin(const struct hda_codec *c)
{
    for (unsigned i = 0; i < c->nwidgets; i++)
        if (c->widget[i].type == HDA_PIN && (c->widget[i].pin_caps & (HDA_PINCAP_HDMI | HDA_PINCAP_DP))) return true;
    return false;
}

/* ---- the codecs ---- */
/* Read every codec that has reported. The first with an analog output is taken into hda.codec and hda.out;
 * the others are logged and left alone. */
static bool read_codecs(uint16_t present)
{
    static struct hda_codec c;          /* 2 KB: not on the stack */
    bool found = false, display = false;
    for (unsigned cad = 0; cad < HDA_CODECS; cad++) {
        if (!(present & (1u << cad))) continue;
        unsigned ctx = cad;
        int r = hda_codec_read(&c, hda_verb, &ctx);
        if (r) {
            kprintf("[hda] codec %u: %s\n", cad, r == HDA_E_NO_AUDIO ? "no audio function group" : "cannot be read");
            continue;
        }
        bool hdmi = has_display_pin(&c);
        kprintf("[hda] codec %u: %04x:%04x, %u widgets%s%s\n", cad, (unsigned)(c.vendor >> 16), (unsigned)(c.vendor & 0xFFFF),
                c.nwidgets, c.cut ? " (more not read)" : "", hdmi ? ", display" : "");
        log_pins(&c);
        if (hdmi) {
            display = true;
            log_display(cad, &c);
            if (!hda.has_display) {
                hda.has_display = true;
                hda.display_cad = cad;
                hda.display = c;
            }
        } else if (!found && !hda_out_plan(&c, &hda.out)) {
            found = true;
            hda.cad = cad;
            hda.codec = c;
        }
    }
    if (!display) kprintf("[hda] no display codec reported (it may need the graphics unit's audio power first)\n");
    return found;
}

/* Which output plays. Only the analog jacks today; a monitor's sound would be chosen here. */
static bool select_output(uint16_t present) { return read_codecs(present); }

/* ---- start ---- */
static bool give_up(const char *why)
{
    kprintf("[hda] %s: no sound from this controller\n", why);
    hda_ctl_halt();
    pci_set_master(hda.pci, false);     /* the rings stay allocated: nothing may write to freed memory */
    return false;
}

/* Find an Intel controller and a codec with an analog output, and register it as the sound device
 * (include/snddev.h). Task context, once. False, with the machine left as if it had no such device: there is
 * no controller, no codec answers, or none has an output. */
static bool hda_start(void)
{
    const struct pci_dev *d = find();
    if (!d) return false;
    hda.pci = d;
    enum iommu_state iommu = iommu_translation(0, d->bus, d->devfn);    /* before anything is written */
    if (!hda_dma_allowed(iommu)) {
        kprintf("[hda] DMA is or may be remapped (IOMMU %s): the controller is left alone, no sound\n",
                iommu == IOMMU_ON ? "on" : "unknown");
        return false;
    }
    pci_set_master(d, false);           /* first: DMA that the firmware left running stops here */
    power_on(d);
    pci_enable_memory(d);
    struct pci_bar bar;
    hda.regs = (uintptr_t)pci_map_bar(d, 0, IO_UNCACHED, &bar);
    if (!hda.regs || hda_r16(HDA_GCAP) == 0xFFFF) {
        kprintf("[hda] %04x:%04x: the registers cannot be read\n", d->vendor, d->device);
        return false;
    }
    hda.gcap = hda_r16(HDA_GCAP);
    kprintf("[hda] %04x:%04x class %02x%02x at %02x:%02x.%u, version %u.%u, GCAP %04x: %u out, %u in, %s-bit\n",
            d->vendor, d->device, d->class, d->subclass, d->bus, PCI_DEV(d), PCI_FN(d), hda_r8(HDA_VMAJ),
            hda_r8(HDA_VMIN), hda.gcap, (hda.gcap >> 12) & 0xF, (hda.gcap >> 8) & 0xF, hda.gcap & 1 ? "64" : "32");
    if (!((hda.gcap >> 12) & 0xF)) return give_up("no output stream");
    pci_set_stop(d, stop);
    keep_coherent(d);
    if (!hda_ctl_reset()) return give_up("the reset did not finish");
    uint16_t present = hda_r16(HDA_STATESTS) & 0x7FFF;
    if (!present) return give_up("no codec answered");
    if (!hda_ctl_rings()) return give_up("out of memory");
    if (!select_output(present)) return give_up("no codec with an analog output");
    log_outputs();
    hda.has_input = ((hda.gcap >> 8) & 0xF) && !hda_in_plan(&hda.codec, &hda.in);
    log_input();
    if (!hda_stream_register()) return give_up("not registered");
    return true;
}

DRIVER(hda, DRIVER_SOUND, 20, hda_start, hda_devices);
