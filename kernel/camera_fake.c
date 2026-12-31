/* A camera that exists only in test builds (make CAMERA_FAKE=1): a source for the camera core that draws a
 * moving pattern, in YUY2 and as baseline JPEG, so that everything above the driver is tested without
 * hardware. Nothing is plugged in until the command says so:
 *
 *   camfake plug [2]     a camera appears (with 2: the second one, whose JPEG frames carry Huffman tables)
 *   camfake unplug [2]   it goes away, also while it streams
 *   camfake stall        running streams deliver nothing until "camfake resume"
 *   camfake nobw         the next start fails for lack of bandwidth
 *   camfake hold         another program ("recorder") takes the first camera, until "camfake release" */
#ifdef CAMERA_FAKE
#include "kernel.h"
#include "c3os.h"
#include "c3os_syscall.h"
#include "camera.h"

struct fake {
    const char *name;
    const struct cam_mode *modes;
    int count;
    bool tables;                    /* JPEG frames with their Huffman tables; most webcams leave them out */
    int id;                         /* camera id while plugged in, else -1 */
    struct camera_sink *sink;
    int mode;
    volatile bool quit;
    sem_t done;
};

#define YUY2(w, h) { CAM_FMT_YUY2, w, h, 333333, (w) * (h) * 2 }
#define MJPG(w, h) { CAM_FMT_MJPG, w, h, 333333, (w) * (h) / 2 }
static const struct cam_mode modes1[] = { YUY2(640, 480), YUY2(320, 240), MJPG(1280, 720), MJPG(640, 480) };
static const struct cam_mode modes2[] = { YUY2(320, 240), MJPG(640, 480) };

static struct fake fakes[2] = {
    { .name = "Fake Camera", .modes = modes1, .count = 4, .id = -1 },
    { .name = "Fake Camera 2", .modes = modes2, .count = 2, .tables = true, .id = -1 },
};
static volatile bool stalled, no_bandwidth;
static struct camera_handle *held;

/* ---- the picture: eight vertical bars and a white square that moves across them ---- */

struct yuv { uint8_t y, u, v; };

static struct yuv pixel(int x, int y, int w, int h, uint32_t t)
{
    static const struct yuv bars[8] = {
        { 235, 128, 128 }, { 210, 16, 146 }, { 170, 166, 16 }, { 145, 54, 34 },
        { 106, 202, 222 }, { 81, 90, 240 }, { 41, 240, 110 }, { 16, 128, 128 },
    };
    int side = h / 4, left = (int)(t * 8 % (uint32_t)(w - side)), top = (h - side) / 2;
    if (x >= left && x < left + side && y >= top && y < top + side) return (struct yuv){ 235, 128, 128 };
    return bars[x * 8 / w];
}

static uint32_t draw_yuy2(uint8_t *out, int w, int h, uint32_t t)
{
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x += 2, out += 4) {
            struct yuv a = pixel(x, y, w, h, t), b = pixel(x + 1, y, w, h, t);
            out[0] = a.y; out[1] = a.u; out[2] = b.y; out[3] = a.v;
        }
    return (uint32_t)w * (uint32_t)h * 2;
}

/* ---- the same as JPEG: every 8x8 block has one value, so only DC coefficients are coded ---- */

struct jpeg { uint8_t *p, *end; uint32_t bits; int n; };

static void byte(struct jpeg *j, unsigned v) { if (j->p < j->end) *j->p++ = (uint8_t)v; }
static void word(struct jpeg *j, unsigned v) { byte(j, v >> 8); byte(j, v); }

static void put(struct jpeg *j, unsigned code, int len)
{
    j->bits = j->bits << len | (code & ((1u << len) - 1));
    j->n += len;
    while (j->n >= 8) {
        unsigned v = j->bits >> (j->n -= 8) & 0xff;
        byte(j, v);
        if (v == 0xff) byte(j, 0);              /* stuffing */
    }
}

/* One block: the DC difference in the standard table of its kind, then "end of block" */
static void block(struct jpeg *j, int value, int *last, bool chroma, bool tables)
{
    static const uint16_t code[2][9] = { { 0x0, 0x2, 0x3, 0x4, 0x5, 0x6, 0xe, 0x1e, 0x3e },
                                         { 0x0, 0x1, 0x2, 0x6, 0xe, 0x1e, 0x3e, 0x7e, 0xfe } };
    static const uint8_t len[2][9] = { { 2, 3, 3, 3, 3, 3, 4, 5, 6 }, { 2, 2, 2, 3, 4, 5, 6, 7, 8 } };
    int diff = value - 128 - *last, size = 0;
    *last = value - 128;
    for (int m = diff < 0 ? -diff : diff; m; m >>= 1) size++;
    put(j, code[chroma][size], len[chroma][size]);
    if (size) put(j, (unsigned)(diff < 0 ? diff - 1 : diff), size);
    if (tables) put(j, 0, 1);                   /* the AC table of these frames holds only "end of block" */
    else if (chroma) put(j, 0x0, 2);            /* the standard tables' "end of block" */
    else put(j, 0xa, 4);
}

/* The standard DC tables, and AC tables of one symbol */
static void huffman_tables(struct jpeg *j)
{
    static const uint8_t dc[2][16] = { { 0, 1, 5, 1, 1, 1, 1, 1, 1 }, { 0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1 } };
    word(j, 0xffc4);
    word(j, 2 + 2 * (17 + 12) + 2 * (17 + 1));
    for (int t = 0; t < 2; t++) {
        byte(j, t);
        for (int i = 0; i < 16; i++) byte(j, dc[t][i]);
        for (int i = 0; i < 12; i++) byte(j, i);
        byte(j, 0x10 | t);
        for (int i = 0; i < 16; i++) byte(j, i == 0);
        byte(j, 0);
    }
}

static uint32_t draw_jpeg(uint8_t *out, uint32_t room, int w, int h, uint32_t t, bool tables)
{
    struct jpeg j = { out, out + room, 0, 0 };
    word(&j, 0xffd8);
    word(&j, 0xffdb);                           /* one quantization table: the DC step is 8 */
    word(&j, 2 + 65);
    byte(&j, 0);
    for (int i = 0; i < 64; i++) byte(&j, 8);
    word(&j, 0xffc0);                           /* baseline, 4:2:2 */
    word(&j, 17);
    byte(&j, 8); word(&j, h); word(&j, w); byte(&j, 3);
    byte(&j, 1); byte(&j, 0x21); byte(&j, 0);
    byte(&j, 2); byte(&j, 0x11); byte(&j, 0);
    byte(&j, 3); byte(&j, 0x11); byte(&j, 0);
    if (tables) huffman_tables(&j);
    word(&j, 0xffda);
    word(&j, 12);
    byte(&j, 3); byte(&j, 1); byte(&j, 0x00); byte(&j, 2); byte(&j, 0x11); byte(&j, 3); byte(&j, 0x11);
    byte(&j, 0); byte(&j, 63); byte(&j, 0);

    int last[3] = { 0, 0, 0 };
    for (int y = 4; y - 4 < h; y += 8)
        for (int x = 0; x < w; x += 16) {
            struct yuv a = pixel(x + 4, y < h ? y : h - 1, w, h, t);
            struct yuv b = pixel(x + 12 < w ? x + 12 : w - 1, y < h ? y : h - 1, w, h, t);
            block(&j, a.y, &last[0], false, tables);
            block(&j, b.y, &last[0], false, tables);
            block(&j, a.u, &last[1], true, tables);
            block(&j, a.v, &last[2], true, tables);
        }
    if (j.n) put(&j, 0x7f, 8 - j.n);            /* padded with ones */
    word(&j, 0xffd9);
    return j.p < j.end ? (uint32_t)(j.p - out) : 0;
}

/* ---- the source ---- */

static void worker(void *arg)
{
    struct fake *f = arg;
    const struct cam_mode *m = &f->modes[f->mode];
    for (uint32_t t = 0; !f->quit; t++) {
        uint64_t begin = platform_time_us();
        if (!stalled) {
            uint32_t room, bytes;
            uint8_t *buf = camera_fill_buffer(f->sink, &room);
            if (m->format == CAM_FMT_YUY2) bytes = room >= m->frame_max ? draw_yuy2(buf, m->width, m->height, t) : 0;
            else bytes = draw_jpeg(buf, room, m->width, m->height, t, f->tables);
            camera_frame_done(f->sink, bytes, begin);
        }
        uint32_t spent = (uint32_t)((platform_time_us() - begin) / 1000), period = m->interval / 10000;
        task_sleep(spent < period ? period - spent : 1);
    }
    sem_post(&f->done);
}

static int fake_modes(void *dev, struct cam_mode *out, int max)
{
    const struct fake *f = dev;
    int n = f->count < max ? f->count : max;
    memcpy(out, f->modes, (size_t)n * sizeof(*out));
    return n;
}

static int fake_start(void *dev, int mode, struct camera_sink *s)
{
    struct fake *f = dev;
    if (f->id < 0) return -C3_ENODEV;
    if (no_bandwidth) { no_bandwidth = false; return -C3_ENOSPC; }
    f->sink = s;
    f->mode = mode;
    f->quit = false;
    sem_init(&f->done, 0);
    return task_create("camfake", worker, f, 8192, 3, NULL) < 0 ? -C3_EIO : 0;
}

static void fake_stop(void *dev)
{
    struct fake *f = dev;
    f->quit = true;
    sem_wait(&f->done);
}

static const struct camera_source fake_source = { .modes = fake_modes, .start = fake_start, .stop = fake_stop };

APP(camfake, "plug|unplug|stall|resume|nobw|hold|release [2]", "test hook: the fake camera")
{
    struct fake *f = &fakes[argc > 2 && !strcmp(argv[2], "2")];
    const char *what = argc > 1 ? argv[1] : "";
    if (!strcmp(what, "plug") && f->id < 0) f->id = camera_register(f->name, &fake_source, f);
    else if (!strcmp(what, "unplug") && f->id >= 0) {
        int id = f->id;
        f->id = -1;
        camera_unregister(id);
    }
    else if (!strcmp(what, "stall")) stalled = true;
    else if (!strcmp(what, "resume")) stalled = false;
    else if (!strcmp(what, "nobw")) no_bandwidth = true;
    else if (!strcmp(what, "hold") && !held && f->id >= 0) {
        if (camera_open((uint32_t)f->id, "recorder", current_task->uid, true, &held)) return 1;
    }
    else if (!strcmp(what, "release") && held) {
        camera_close(held);
        held = NULL;
    }
    else {
        printf("usage: camfake plug|unplug|stall|resume|nobw|hold|release [2]\n");
        return 1;
    }
    printf("camfake: %s\n", what);
    return 0;
}
#endif
