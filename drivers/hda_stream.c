/* HDA playback: one output stream over a cyclic buffer of 10 ms periods, and the sound device (include/snddev.h)
 * that the audio task drives, which also records through hda_capture.c. See hda_hw.h.
 *
 * The interrupt may never come (on a PC without MSI the legacy line can stay silent), so the position is read
 * from the stream's LPIB register and the device asks the audio task to look every few milliseconds while a
 * stream runs (snddev.poll_ms). An interrupt, when it comes, only wakes that task sooner. Every op runs in the
 * audio task. */
#include "hda_hw.h"
#include "hda_policy.h"
#include "settings.h"
#include "vfs.h"
#include "c3os.h"      /* millis() */

#define WAKE_MS         50          /* longest wait for a codec to reach D0 */

static struct snddev snd;


/* A call into the graphics driver is under way: a shutdown must then leave the marker */
static volatile bool in_gpu;

static int gpu_info(struct igd_audio_info *out)
{
    in_gpu = true;
    int r = igd_audio_info(out);
    in_gpu = false;
    return r;
}

static int gpu_enable(uint32_t rate_hz)
{
    in_gpu = true;
    int r = igd_audio_enable(rate_hz);
    in_gpu = false;
    return r;
}

static const struct hda_hdmi_gpu gpu = { gpu_info, gpu_enable, igd_audio_disable, task_sleep };

/* ---- the switch against a hang (hda_guard.h) ---- */
#define MARKER  "/etc/sound-hdmi.trying"

static bool sw_enabled(void) { return setting_get_int("sound.output.hdmi", 1) != 0; }
static void sw_disable(void) { setting_set_int("sound.output.hdmi", 0); settings_flush(); }
static bool sw_marker_exists(void) { struct vstat st; return vfs_stat(MARKER, &st) == 0; }
static void sw_marker_remove(void) { vfs_remove(MARKER); vfs_sync(); }
static uint32_t sw_now(void) { return millis(); }

static int sw_marker_write(void)
{
    int fd = vfs_open(MARKER, VO_WRITE | VO_CREAT | VO_TRUNC);
    if (fd < 0) return -1;
    int err = vfs_write(fd, "1\n", 2) != 2 || vfs_fsync(fd);
    err |= vfs_close(fd) != 0;
    return err || vfs_sync() ? -1 : 0;
}

static const struct hda_guard_ops sw_ops = { sw_enabled, sw_disable, sw_marker_exists, sw_marker_write,
                                             sw_marker_remove, sw_now };
static struct hda_guard guard;
static struct hda_reader reader;

/* Before the machine restarts or shuts down (kernel/power.c): it is alive, so a marker of the last seconds goes.
 * Not while a call into the graphics driver has not come back. */
void audio_shutdown(void)
{
    if (in_gpu) return;
    hda_guard_done(&guard, &sw_ops);
    hda_reader_stop(&reader, &guard, &sw_ops);
}

static bool monitor_allowed(void)
{
    bool tripped;
    bool on = hda_guard_allows(&guard, &sw_ops, &tripped);
    if (tripped)
        kprintf("[hda] the machine did not survive turning on the monitor's sound: HDMI stays off until the monitor "
                "is chosen as the output\n");
    return on;
}

/* The monitor as last read (hda_look), for the list of outputs */
static struct igd_audio_info seen;
static int read_monitor(void) { return gpu_info(&seen); }

static void hda_look(struct snddev *d)
{
    if (!hda.has_display) return;
    static uint32_t looked_ms;              /* the task comes every few milliseconds while a stream runs */
    if (reader.watch.looked && millis() - looked_ms < 500) return;
    looked_ms = millis();
    hda_guard_tick(&guard, &sw_ops);
    if (!monitor_allowed()) {
        hda_reader_stop(&reader, &guard, &sw_ops);
        reader = (struct hda_reader){ 0 };  /* read again when the switch is on */
        return;
    }
    hda_reader_look(&reader, &guard, &sw_ops, igd_audio_connected(), read_monitor);
}

/* The ids of the outputs: the analog ones are 1 + their index in hda.out */
#define PORT_MONITOR    (HDA_OUT_MAX + 1)

static void monitor_name(const struct igd_audio_info *info, char *name, size_t n);

/* One line when the display codec is set up, again only when the monitor is another one */
static void log_monitor(void)
{
    static struct igd_audio_info info;
    static char line[80];
    char now[80], name[32] = "";
    unsigned port = 0;
    if (!gpu_info(&info)) {
        port = info.port;
        monitor_name(&info, name, sizeof(name));
    }
    ksnprintf(now, sizeof(now), "port %u, pin %02x, \"%s\"", port, hda.hdmi.path.nid[0], name);
    if (!strcmp(now, line)) return;
    strlcpy(line, now, sizeof(line));
    kprintf("[hda] monitor sound set up: %s\n", line);
}

/* Turn the monitor's sound on. When that fails the jacks play. */
static void monitor_start(void)
{
    if (!hda.has_display || !monitor_allowed()) return;
    if (!hda_guard_arm(&guard, &sw_ops)) return;
    hda.dead &= (uint16_t)~(1u << hda.display_cad);
    int r = hda_hdmi_start(&hda.hdmi, &hda.display, &gpu, HDA_TAG, hda_verb, &hda.display_cad);
    if (r) hda_guard_done(&guard, &sw_ops);
    if (!r) log_monitor();
    if (r == HDA_E_IO) kprintf("[hda] the display codec could not be set up: the monitor stays silent\n");
    static int logged;              /* the same answer comes at every start: it is said once */
    if (hda.hdmi.gpu_err && hda.hdmi.gpu_err != logged) {
        logged = hda.hdmi.gpu_err;
        kprintf("[hda] no monitor sound from the graphics driver (error %d): sound stays on the jack\n", logged);
    }
}

static void monitor_stop(void)
{
    if (!hda.hdmi.on) return;
    hda_hdmi_stop(&hda.hdmi, &gpu, hda_verb, &hda.display_cad);
    hda_guard_done(&guard, &sw_ops);
}

/* The pins and the monitor as hda.port says, during a stream. The sound is never left without a way out: where
 * the monitor cannot be used, or nothing is known to be plugged in, every jack plays. */
static void follow_port(void)
{
    if (hda.port == PORT_MONITOR && !hda.hdmi.on) monitor_start();
    if (hda.port != PORT_MONITOR) monitor_stop();
    unsigned mask = ~0u;
    if (hda.port == PORT_MONITOR && hda.hdmi.on) mask = 0;
    if (hda.port == PORT_MONITOR && !hda.hdmi.on) snd.keep = false;     /* it cannot be used: nothing to keep */
    else if (hda.port >= 1 && hda.port <= hda.out.n) mask = 1u << (hda.port - 1);
    hda_out_route(&hda.codec, &hda.out, mask, hda_verb, &hda.cad);
}

/* The name a monitor gives itself in its ELD (CTA-861: its length in byte 4, the text from byte 20) */
static void monitor_name(const struct igd_audio_info *info, char *name, size_t n)
{
    size_t len = info->eld_len > 20 ? info->eld[4] & 0x1F : 0, k = 0;
    while (k < len && k + 1 < n && 20 + k < info->eld_len && info->eld[20 + k] >= ' ') {
        name[k] = (char)info->eld[20 + k];
        k++;
    }
    name[k] = 0;
}

static int hda_ports(struct snddev *d, struct audio_port *list, int max)
{
    int n = 0;
    hda.dead &= (uint16_t)~(1u << hda.cad);
    for (unsigned i = 0; i < hda.out.n && n < max; i++) {
        const struct hda_widget *pin = hda_widget(&hda.codec, hda.out.out[i].path.nid[0]);
        enum hda_role role = hda.out.out[i].role;
        unsigned at = pin ? HDA_CFG_LOCATION(pin->config) & 0xF : 0;
        list[n++] = (struct audio_port){
            .id = (uint8_t)(i + 1),
            .kind = role == HDA_ROLE_HEADPHONE ? AUDIO_PORT_HEADPHONES : AUDIO_PORT_SPEAKERS,
            .place = role == HDA_ROLE_SPEAKER ? AUDIO_PLACE_BUILTIN : at == 2 ? AUDIO_PLACE_FRONT : AUDIO_PLACE_REAR,
            .plugged = hda_out_plugged(&hda.codec, &hda.out, i, hda_verb, &hda.cad),
        };
    }
    /* Switched off, it is listed all the same, without asking the graphics unit: choosing it switches it on */
    bool held = hda.has_display && !sw_enabled();
    if (hda.has_display && n < max && (held || reader.read)) {
        list[n] = (struct audio_port){ .id = PORT_MONITOR, .kind = AUDIO_PORT_MONITOR, .place = AUDIO_PLACE_HDMI,
                                       .plugged = 1, .held = held };
        if (!held) monitor_name(&seen, list[n].name, sizeof(list[n].name));
        n++;
    }
    return n;
}

/* A monitor needs a moment to lock to sound that starts: a short sound would be lost whole. While it is the output
 * the stream stays started and sends silence in between. */
static void hda_route(struct snddev *d, unsigned id)
{
    hda.port = id;
    d->keep = id == PORT_MONITOR;
    if (d->running & SNDDEV_PLAY) follow_port();
}

static int16_t *slot(uint64_t period) { return hda.buf + (period % HDA_PERIODS) * AUDIO_PERIOD_SAMPLES; }

static uint32_t sd_reg(unsigned reg) { return HDA_SD(hda.sd) + reg; }

/* Read where the hardware is, and silence what it has played */
static void follow(void)
{
    uint64_t now = platform_time_us(), first;
    uint8_t status = hda_r8(sd_reg(SD_STS));
    if (status & (SDSTS_FIFOE | SDSTS_DESE)) {
        hda.fifo_errors++;
        hda_w8(sd_reg(SD_STS), status & (SDSTS_FIFOE | SDSTS_DESE));
    }
    unsigned n = hda_ring_advance(&hda.ring, hda_r32(sd_reg(SD_LPIB)), now - hda.read_us, &first);
    hda.read_us = now;
    for (unsigned i = 0; i < n; i++) memset(slot(first + i), 0, HDA_PERIOD_BYTES);
}

bool hda_stream_reset(unsigned sd)
{
    static const uint8_t states[] = { SDCTL_SRST, 0 };
    hda_w8((HDA_SD(sd) + SD_CTL), 0);
    for (unsigned i = 0; i < 1000 && (hda_r8((HDA_SD(sd) + SD_CTL)) & SDCTL_RUN); i++) platform_delay_us(10);
    for (unsigned s = 0; s < 2; s++) {
        unsigned i = 0;
        hda_w8((HDA_SD(sd) + SD_CTL), states[s]);
        while ((hda_r8((HDA_SD(sd) + SD_CTL)) & SDCTL_SRST) != states[s]) {
            if (++i > 1000) return false;
            platform_delay_us(10);
        }
    }
    return true;
}

/* Wait for the codec's function group to report D0 */
void hda_wait_awake(void)
{
    uint32_t state = 0;
    for (unsigned ms = 0; ms < WAKE_MS; ms += 5) {
        if (hda_verb(&hda.cad, hda.codec.afg, HDA_VERB_GET_POWER, 0, &state) < 0 || !((state >> 4) & 0xF)) return;
        task_sleep(5);
    }
}

void hda_stream_irq(unsigned sd, bool on)
{
    hda.int_on = on ? hda.int_on | (1u << sd) : hda.int_on & ~(1u << sd);
    hda_w32(HDA_INTCTL, hda.int_on ? INTCTL_GIE | hda.int_on : 0);
}

static int hda_start_dir(struct snddev *d, unsigned dir)
{
    if (dir == SNDDEV_CAPTURE) return hda.has_input ? hda_capture_start() : -1;
    hda.dead &= (uint16_t)~(1u << hda.cad);             /* a codec that timed out is asked again */
    if (!hda_stream_reset(hda.sd)) return -1;
    memset(hda.buf, 0, HDA_PERIODS * HDA_PERIOD_BYTES);
    hda_ring_reset(&hda.ring, HDA_PERIODS, HDA_PERIOD_BYTES);
    hda_w32(sd_reg(SD_CTL), SDCTL_TAG(HDA_TAG));
    hda_w32(sd_reg(SD_CBL), HDA_PERIODS * HDA_PERIOD_BYTES);
    hda_w16(sd_reg(SD_LVI), HDA_PERIODS - 1);
    hda_w16(sd_reg(SD_FMT), HDA_FORMAT_48K_16_2);
    hda_w32(sd_reg(SD_BDPL), (uint32_t)hda.bdl_phys);
    hda_w32(sd_reg(SD_BDPU), (uint32_t)(hda.bdl_phys >> 32));
    hda_w8(sd_reg(SD_STS), SDSTS_ALL);

    if (hda_out_setup(&hda.codec, &hda.out, HDA_TAG, hda_verb, &hda.cad)) return -1;    /* muted */
    hda_wait_awake();
    follow_port();
    __sync_synchronize();
    hda_stream_irq(hda.sd, true);
    hda.read_us = platform_time_us();
    hda_w32(sd_reg(SD_CTL), SDCTL_TAG(HDA_TAG) | SDCTL_RUN | SDCTL_IOCE);     /* the first period is silent */
    if (hda_out_mute(&hda.codec, &hda.out, false, hda_verb, &hda.cad)) {
        hda_w8(sd_reg(SD_CTL), 0);
        hda_stream_irq(hda.sd, false);
        monitor_stop();
        return -1;
    }
    return 0;
}

static void hda_stop_dir(struct snddev *d, unsigned dir)
{
    if (dir == SNDDEV_CAPTURE) { hda_capture_stop(); return; }
    hda_out_mute(&hda.codec, &hda.out, true, hda_verb, &hda.cad);       /* before the DMA stops: no pop */
    hda_stream_irq(hda.sd, false);
    if (!hda_stream_reset(hda.sd)) kprintf("[hda] the stream did not stop\n");
    hda_out_off(&hda.codec, &hda.out, hda_verb, &hda.cad);
    monitor_stop();                                                    /* after the stream has stopped */
    if (!hda.reported) {
        hda.reported = true;
        kprintf("[hda] first stream: %u periods, %u interrupts%s\n", (unsigned)(hda.ring.played / HDA_PERIOD_BYTES),
                (unsigned)hda.irqs, hda.irqs ? "" : " (polling only)");
    }
}

static int hda_play_space(struct snddev *d)
{
    follow();
    return (int)hda_ring_space(&hda.ring, HDA_QUEUE);
}

static int hda_play(struct snddev *d, const int16_t *period)
{
    memcpy(slot(hda_ring_put(&hda.ring)), period, HDA_PERIOD_BYTES);
    __sync_synchronize();
    return 0;
}

static int hda_capture(struct snddev *d, int16_t *period) { return hda_capture_read(period); }

static int hda_info(struct snddev *d, char *b, int max)
{
    int n = ksnprintf(b, max, "position %u of %u interrupts %u late %u fifo-errors %u\n",
                      (unsigned)hda_r32(sd_reg(SD_LPIB)), (unsigned)(HDA_PERIODS * HDA_PERIOD_BYTES),
                      (unsigned)hda.irqs, (unsigned)hda.ring.lapped, (unsigned)hda.fifo_errors);
    if (hda.has_input && n < max)
        n += ksnprintf(b + n, max - n, "input pin %02x position %u late %u fifo-errors %u\n",
                       hda.in.path.nid[hda.in.path.n - 1], (unsigned)hda_r32(HDA_SD(hda.in_sd) + SD_LPIB),
                       (unsigned)hda.in_ring.lapped, (unsigned)hda.in_errors);
    return n < max ? n : max - 1;
}

/* A legacy line may be shared: only the two streams' status is this driver's, and clearing it releases the line. A
 * message (MSI) is sent when a cause appears, so every one that is enabled is cleared: the stream's, and the
 * controller's answer ring, which INTCTL does not enable but which is cleared too when it shows. */
static void hda_isr(void *arg)
{
    uint32_t pending = hda_r32(HDA_INTSTS);
    uint32_t in = hda.has_input ? 1u << hda.in_sd : 0;
    if (pending == 0xFFFFFFFFu || !(pending & ((1u << hda.sd) | in))) return;
    if (pending & (1u << hda.sd)) hda_w8(sd_reg(SD_STS), SDSTS_ALL);
    if (pending & in) hda_w8(HDA_SD(hda.in_sd) + SD_STS, SDSTS_ALL);
    if (pending & INTSTS_CIS) hda_w8(HDA_RIRBSTS, RIRBSTS_ALL);
    hda.irqs++;
    snddev_wake(&snd);
}

static const struct snddev_ops hda_ops = { hda_start_dir, hda_stop_dir, hda_play_space, hda_play, hda_capture, hda_info,
                                           hda_ports, hda_look, hda_route };

bool hda_stream_register(void)
{
    unsigned dma = hda.gcap & 1 ? 0 : DMA_BELOW_4G;
    hda.sd = (hda.gcap >> 8) & 0xF;             /* the first output stream comes after the input streams */
    hda.bdl = dma_alloc(HDA_PERIODS * sizeof(*hda.bdl), 128, dma, &hda.bdl_phys);
    hda.buf = dma_alloc(HDA_PERIODS * HDA_PERIOD_BYTES, 128, dma, &hda.buf_phys);
    if (!hda.bdl || !hda.buf) {
        kprintf("[hda] out of memory\n");
        return false;
    }
    for (unsigned i = 0; i < HDA_PERIODS; i++)
        hda.bdl[i] = (struct hda_bdl){ hda.buf_phys + (uint64_t)i * HDA_PERIOD_BYTES, HDA_PERIOD_BYTES, 1 };

    if (hda.has_input) hda_capture_alloc(dma);
    snd.driver = "intel-hda";
    snd.caps = SNDDEV_PLAY | (hda.has_input ? SNDDEV_CAPTURE : 0);
    snd.ops = &hda_ops;
    snd.queue = HDA_QUEUE;
    snd.poll_ms = HDA_POLL_MS;
    if (snddev_register(&snd) != 0) return false;
    if (pci_msi_request(hda.pci, hda_isr, NULL) == 0) kprintf("[hda] MSI interrupt\n");
    else if (pci_irq_request(hda.pci, hda_isr, NULL) >= 0) kprintf("[hda] interrupt line\n");
    else kprintf("[hda] no interrupt: polling\n");
    return true;
}
