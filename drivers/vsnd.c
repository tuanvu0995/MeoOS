/* virtio-sound (modern, any transport: see virtio.h): a sound device for the audio layer (include/snddev.h).
 * Written from the virtio specification, section "Sound Device" (device id 25).
 * QEMU: -audiodev <backend>,id=a0 -device virtio-sound-device,audiodev=a0 (ARM64) or virtio-sound-pci (amd64)
 *
 * Built only with "make AUDIO=1". Playback is tested in QEMU 11.2.0 by tools/audio-qemu-test.py; capture has
 * not run yet (docs/system/audio-design.md).
 *
 * Four queues: control (commands, polled), event (only counted), tx (playback) and rx (capture). The driver
 * uses the first output stream, and the first input stream, that take 48 kHz signed 16-bit; playback is
 * stereo, capture stereo or mono (made stereo here). Every period is one buffer on the tx or rx queue:
 * a 4-byte header, the frames and an 8-byte status the device writes. The device returns a tx buffer when
 * it has played it; that interrupt wakes the audio task, which queues the next period. SNDDEV_QUEUE
 * buffers per direction, so the device holds 20 ms.
 *
 * Every function here runs in the audio task (or at start-up); the interrupt handler only acknowledges
 * and wakes that task. */
#include "kernel.h"
#include "virtio.h"
#include "snddev.h"
#include "driver.h"

#define Q_CTL   0
#define Q_EVT   1
#define Q_TX    2
#define Q_RX    3
#define QN      8                   /* ring size: SNDDEV_QUEUE buffers of three descriptors fit */
#define EVENTS  4                   /* event buffers offered to the device */
#define STREAMS 8                   /* streams of the device that are looked at */
#define CTL_MS  1000                /* longest wait for the answer to a command */

/* request and status codes, formats and rates: the numbers of the specification */
#define R_PCM_INFO          0x0100
#define R_PCM_SET_PARAMS    0x0101
#define R_PCM_PREPARE       0x0102
#define R_PCM_RELEASE       0x0103
#define R_PCM_START         0x0104
#define R_PCM_STOP          0x0105
#define EVT_PCM_XRUN        0x1101
#define S_OK                0x8000
#define D_OUTPUT            0
#define D_INPUT             1
#define FMT_S16             5
#define RATE_48000          7

#define PERIOD_BYTES        (AUDIO_PERIOD_SAMPLES * sizeof(int16_t))

struct snd_query    { uint32_t code, start_id, count, size; };
struct snd_pcm_info { uint32_t hda_fn_nid, features; uint64_t formats, rates;
                      uint8_t direction, channels_min, channels_max, pad[5]; };
struct snd_pcm_hdr  { uint32_t code, stream_id; };
struct snd_params   { uint32_t code, stream_id, buffer_bytes, period_bytes, features;
                      uint8_t channels, format, rate, pad; };
struct snd_status   { uint32_t status, latency_bytes; };
struct snd_event    { uint32_t code, data; };

/* One period on the tx or rx queue; slot i uses the descriptors 3i (header), 3i+1 (frames), 3i+2 (status) */
struct slot {
    uint32_t stream_id;
    struct snd_status status;
    int16_t frames[AUDIO_PERIOD_SAMPLES];
};

static struct {
    struct virtio_dev dev;
    struct virtq ctl, evt, tx, rx;
    int out_id, in_id;              /* stream numbers, -1: the device has none that fits */
    unsigned in_channels;
    struct slot *txs, *rxs;         /* SNDDEV_QUEUE each */
    bool tx_busy[SNDDEV_QUEUE];
    struct snd_event *events;
    uint32_t *req;                  /* one command and its answer: 32 bytes and 4 + STREAMS * 32 bytes */
    uint32_t *resp;
    bool dead;                      /* a command got no answer yet: none is sent until it comes */
    uint32_t dev_xruns, errors;     /* XRUN events from the device, periods it reported as failed */
} vs;
static struct snddev snd;

/* Send one command and wait for the answer (resp_len bytes, starting with the status). Sleeps. */
static int ctl(uint32_t req_len, uint32_t resp_len)
{
    if (vs.dead) {                                  /* a late answer frees the queue again */
        if (!virtq_take(&vs.ctl, NULL, NULL)) return -1;
        vs.dead = false;
    }
    vs.resp[0] = 0;
    vs.ctl.desc[0] = (struct vq_desc){ virt_to_phys(vs.req), req_len, VD_NEXT, 1 };
    vs.ctl.desc[1] = (struct vq_desc){ virt_to_phys(vs.resp), resp_len, VD_WRITE, 0 };
    virtq_add(&vs.ctl, 0);
    virtq_kick(&vs.ctl);
    for (int ms = 0; !virtq_take(&vs.ctl, NULL, NULL); ms++) {
        if (ms >= CTL_MS) {
            vs.dead = true;
            kprintf("[vsnd] no answer to command 0x%x\n", (unsigned)vs.req[0]);
            return -1;
        }
        task_sleep(1);
    }
    return vs.resp[0] == S_OK ? 0 : -1;
}

static int pcm_cmd(uint32_t code, int stream)
{
    *(struct snd_pcm_hdr *)vs.req = (struct snd_pcm_hdr){ code, (uint32_t)stream };
    return ctl(sizeof(struct snd_pcm_hdr), sizeof(uint32_t));
}

static void rx_post(unsigned i)
{
    virtq_add(&vs.rx, (uint16_t)(3 * i));
}

static void events_poll(void)
{
    uint32_t id;
    bool any = false;
    while (virtq_take(&vs.evt, &id, NULL)) {
        if (id >= EVENTS) continue;
        if (vs.events[id].code == EVT_PCM_XRUN) vs.dev_xruns++;
        virtq_add(&vs.evt, (uint16_t)id);
        any = true;
    }
    if (any) virtq_kick(&vs.evt);
}

static int vsnd_start_dir(struct snddev *d, unsigned dir)
{
    bool play = dir == SNDDEV_PLAY;
    int id = play ? vs.out_id : vs.in_id;
    unsigned channels = play ? AUDIO_CHANNELS : vs.in_channels;
    uint32_t period_bytes = (uint32_t)(AUDIO_PERIOD_FRAMES * channels * sizeof(int16_t));
    if (id < 0) return -1;
    *(struct snd_params *)vs.req = (struct snd_params){
        R_PCM_SET_PARAMS, (uint32_t)id, SNDDEV_QUEUE * period_bytes, period_bytes, 0,
        (uint8_t)channels, FMT_S16, RATE_48000, 0 };
    if (ctl(sizeof(struct snd_params), sizeof(uint32_t)) != 0) return -1;
    if (pcm_cmd(R_PCM_PREPARE, id) != 0) return -1;
    if (!play) {                                    /* empty buffers are offered before the stream starts */
        for (unsigned i = 0; i < SNDDEV_QUEUE; i++) rx_post(i);
        virtq_kick(&vs.rx);
    }
    if (pcm_cmd(R_PCM_START, id) != 0) { pcm_cmd(R_PCM_RELEASE, id); return -1; }
    return 0;
}

static void vsnd_stop_dir(struct snddev *d, unsigned dir)
{
    bool play = dir == SNDDEV_PLAY;
    int id = play ? vs.out_id : vs.in_id;
    pcm_cmd(R_PCM_STOP, id);
    bool released = pcm_cmd(R_PCM_RELEASE, id) == 0;    /* the device returns every buffer it still holds first */
    uint32_t done;
    while (virtq_take(play ? &vs.tx : &vs.rx, &done, NULL))
        if (play && done / 3 < SNDDEV_QUEUE) vs.tx_busy[done / 3] = false;
    if (play && released) memset(vs.tx_busy, 0, sizeof(vs.tx_busy));    /* else they are still the device's */
}

static int vsnd_play_space(struct snddev *d)
{
    uint32_t id;
    while (virtq_take(&vs.tx, &id, NULL)) {
        unsigned i = id / 3;
        if (i >= SNDDEV_QUEUE) continue;
        vs.tx_busy[i] = false;
        if (vs.txs[i].status.status != S_OK) vs.errors++;
    }
    events_poll();
    int space = 0;
    for (unsigned i = 0; i < SNDDEV_QUEUE; i++) if (!vs.tx_busy[i]) space++;
    return space;
}

static int vsnd_play(struct snddev *d, const int16_t *period)
{
    for (unsigned i = 0; i < SNDDEV_QUEUE; i++) {
        if (vs.tx_busy[i]) continue;
        memcpy(vs.txs[i].frames, period, PERIOD_BYTES);
        vs.tx_busy[i] = true;
        virtq_add(&vs.tx, (uint16_t)(3 * i));
        virtq_kick(&vs.tx);
        return 0;
    }
    return -1;
}

static int vsnd_capture(struct snddev *d, int16_t *period)
{
    uint32_t id, len;
    if (!virtq_take(&vs.rx, &id, &len)) return 0;
    unsigned i = id / 3;
    if (i >= SNDDEV_QUEUE) return 0;
    /* len counts what the device wrote: the frames and the status */
    uint32_t frames = len > sizeof(struct snd_status) ? (len - (uint32_t)sizeof(struct snd_status)) / (2 * vs.in_channels) : 0;
    if (frames > AUDIO_PERIOD_FRAMES) frames = AUDIO_PERIOD_FRAMES;
    if (vs.rxs[i].status.status != S_OK) { vs.errors++; frames = 0; }
    const int16_t *src = vs.rxs[i].frames;
    for (uint32_t k = 0; k < AUDIO_PERIOD_FRAMES; k++) {
        if (k >= frames) period[2 * k] = period[2 * k + 1] = 0;
        else if (vs.in_channels == 1) period[2 * k] = period[2 * k + 1] = src[k];
        else { period[2 * k] = src[2 * k]; period[2 * k + 1] = src[2 * k + 1]; }
    }
    rx_post(i);
    virtq_kick(&vs.rx);
    return 1;
}

static void vsnd_isr(void *arg)
{
    if (virtio_irq_ack(&vs.dev)) snddev_wake(&snd);         /* 0: the (shared) line was raised by another device */
}

static const struct snddev_ops vsnd_ops = { vsnd_start_dir, vsnd_stop_dir, vsnd_play_space, vsnd_play, vsnd_capture,
                                            NULL };

/* The three descriptors of every slot never change: header and frames, then the status the device writes.
 * For capture the device writes the frames as well. */
static void slots_init(struct virtq *q, struct slot *slots, int stream, uint32_t bytes, bool capture)
{
    for (unsigned i = 0; i < SNDDEV_QUEUE; i++) {
        struct slot *s = &slots[i];
        uint16_t d = (uint16_t)(3 * i);
        s->stream_id = (uint32_t)stream;
        q->desc[d]     = (struct vq_desc){ virt_to_phys(&s->stream_id), sizeof(s->stream_id), VD_NEXT,
                                           (uint16_t)(d + 1) };
        q->desc[d + 1] = (struct vq_desc){ virt_to_phys(s->frames), bytes,
                                           (uint16_t)(capture ? VD_NEXT | VD_WRITE : VD_NEXT), (uint16_t)(d + 2) };
        q->desc[d + 2] = (struct vq_desc){ virt_to_phys(&s->status), sizeof(s->status), VD_WRITE, 0 };
    }
}

/* Ask the device for its streams and pick the output and the input that take the system format */
static void pick_streams(uint32_t count)
{
    vs.out_id = vs.in_id = -1;
    if (count > STREAMS) count = STREAMS;
    if (!count) return;
    *(struct snd_query *)vs.req = (struct snd_query){ R_PCM_INFO, 0, count, sizeof(struct snd_pcm_info) };
    if (ctl(sizeof(struct snd_query), (uint32_t)(sizeof(uint32_t) + count * sizeof(struct snd_pcm_info))) != 0) return;
    for (uint32_t i = 0; i < count; i++) {
        struct snd_pcm_info p;                  /* copied: the entries follow a 4-byte status, so are not aligned */
        memcpy(&p, (const uint8_t *)vs.resp + sizeof(uint32_t) + i * sizeof(p), sizeof(p));
        if (!(p.formats & (1ull << FMT_S16)) || !(p.rates & (1ull << RATE_48000))) continue;
        if (p.direction == D_OUTPUT && vs.out_id < 0 && p.channels_min <= 2 && p.channels_max >= 2) vs.out_id = (int)i;
        if (p.direction == D_INPUT && vs.in_id < 0 && p.channels_min <= 2 && p.channels_max >= 1) {
            vs.in_id = (int)i;
            vs.in_channels = p.channels_max >= 2 ? 2 : 1;
        }
    }
}

/* Find the device and register it. False: the machine has no usable virtio-sound device. */
static bool vsnd_start(void)
{
    if (!virtio_find(V_ID_SOUND, 0, &vs.dev)) return false;
    if (!virtio_begin(&vs.dev, 0, NULL)) return false;
    if (!virtio_queue(&vs.ctl, &vs.dev, Q_CTL, QN) || !virtio_queue(&vs.evt, &vs.dev, Q_EVT, QN) ||
        !virtio_queue(&vs.tx, &vs.dev, Q_TX, QN) || !virtio_queue(&vs.rx, &vs.dev, Q_RX, QN)) return false;
    vs.txs = kmalloc_owner(2 * SNDDEV_QUEUE * sizeof(struct slot), OWNER_KERNEL);
    vs.events = kmalloc_owner(EVENTS * sizeof(struct snd_event), OWNER_KERNEL);
    vs.req = kmalloc_owner(32 + sizeof(uint32_t) + STREAMS * sizeof(struct snd_pcm_info), OWNER_KERNEL);
    if (!vs.txs || !vs.events || !vs.req) return false;
    vs.rxs = vs.txs + SNDDEV_QUEUE;
    vs.resp = vs.req + 8;
    memset(vs.txs, 0, 2 * SNDDEV_QUEUE * sizeof(struct slot));

    VQ_AVAIL_FLAGS(&vs.ctl) = 1;                /* no interrupt for answers and events: they are polled */
    VQ_AVAIL_FLAGS(&vs.evt) = 1;
    for (unsigned i = 0; i < EVENTS; i++) {
        vs.evt.desc[i] = (struct vq_desc){ virt_to_phys(&vs.events[i]), sizeof(struct snd_event), VD_WRITE, 0 };
        virtq_add(&vs.evt, (uint16_t)i);
    }
    virtio_ready(&vs.dev);
    virtq_kick(&vs.evt);

    pick_streams(virtio_cfg_r32(&vs.dev, 4));   /* configuration: jacks, streams, chmaps (32 bits each) */
    if (vs.out_id < 0) {
        kprintf("[vsnd] no output stream with 48 kHz 16-bit stereo\n");
        return false;
    }
    slots_init(&vs.tx, vs.txs, vs.out_id, PERIOD_BYTES, false);
    if (vs.in_id >= 0)
        slots_init(&vs.rx, vs.rxs, vs.in_id, (uint32_t)(AUDIO_PERIOD_FRAMES * vs.in_channels * sizeof(int16_t)), true);

    snd.driver = "virtio-sound";
    snd.caps = SNDDEV_PLAY | (vs.in_id >= 0 ? SNDDEV_CAPTURE : 0);
    snd.ops = &vsnd_ops;
    if (snddev_register(&snd) != 0) return false;
    virtio_irq_request(&vs.dev, vsnd_isr, NULL);    /* without it the audio task still looks every 100 ms */
    return true;
}

static const struct driver_device devices[] = { DEVICE_VIRTIO(V_ID_SOUND) };
DRIVER(vsnd, DRIVER_SOUND, 10, vsnd_start, devices);
