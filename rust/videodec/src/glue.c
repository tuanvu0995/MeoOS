/*
 * One small interface over dav1d and libvpx, so that Rust needs to know the layout of a single struct.
 * src/ffi.rs repeats these declarations; keep the two in step.
 */
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "dav1d/dav1d.h"
#include "vpx/vp8dx.h"
#include "vpx/vpx_decoder.h"

/* Largest picture: room for 8K. dav1d and vd_send refuse more before they reserve memory for it. */
#define MAX_PIXELS (8192u * 4352u)

enum { VD_AV1, VD_VP8, VD_VP9 };
enum { VD_OK, VD_NONE, VD_DAMAGED, VD_TOO_LARGE, VD_NO_MEMORY };

_Static_assert(DAV1D_ERR(EAGAIN) < 0, "dav1d tells errors from sizes by their sign");

struct vd_picture {
    const void *plane[3]; /* U and V are NULL for black and white */
    size_t stride[2];     /* bytes, for Y and for U and V */
    int64_t time;
    uint32_t width, height;
    uint32_t bits;
    uint32_t half_width, half_height;
    uint32_t matrix; /* number from ITU-T H.273, 2 is unknown */
    uint32_t full_range;
};

struct vd_decoder {
    int codec;
    /* AV1 */
    Dav1dContext *av1;
    Dav1dData data;
    Dav1dPicture shown;
    /* VP8 and VP9 */
    vpx_codec_ctx_t vpx;
    vpx_codec_iter_t iter;
    int64_t time;
};

static int from_dav1d(int err)
{
    if (err == DAV1D_ERR(ENOMEM)) return VD_NO_MEMORY;
    if (err == DAV1D_ERR(ERANGE)) return VD_TOO_LARGE;
    return VD_DAMAGED;
}

static vpx_codec_iface_t *vpx_interface(int codec)
{
    return codec == VD_VP8 ? vpx_codec_vp8_dx() : vpx_codec_vp9_dx();
}

/* `threads`: how many threads the decoder may have, 1 for none. VP8 stays at one: its threads wait by spinning. */
struct vd_decoder *vd_open(int codec, int threads)
{
    struct vd_decoder *d = calloc(1, sizeof(*d));
    if (!d) return NULL;
    d->codec = codec;
    int failed;
    if (codec == VD_AV1) {
        Dav1dSettings s;
        dav1d_default_settings(&s);
        s.n_threads = threads;
        /* one picture in, one picture out: no delay after a jump, and nothing to drain at the end */
        s.max_frame_delay = 1;
        s.all_layers = 0;
        s.frame_size_limit = MAX_PIXELS;
        failed = dav1d_open(&d->av1, &s) != 0;
    } else {
        const vpx_codec_dec_cfg_t cfg = { .threads = codec == VD_VP9 ? (unsigned)threads : 1 };
        failed = vpx_codec_dec_init(&d->vpx, vpx_interface(codec), &cfg, 0) != VPX_CODEC_OK;
        if (!failed && codec == VD_VP9 && threads > 1) {
            vpx_codec_control(&d->vpx, VP9D_SET_ROW_MT, 1);
            vpx_codec_control(&d->vpx, VP9D_SET_LOOP_FILTER_OPT, 1);
        }
    }
    if (failed) {
        free(d);
        return NULL;
    }
    return d;
}

void vd_close(struct vd_decoder *d)
{
    if (d->codec == VD_AV1) {
        dav1d_data_unref(&d->data);
        dav1d_picture_unref(&d->shown);
        dav1d_close(&d->av1);
    } else {
        vpx_codec_destroy(&d->vpx);
    }
    free(d);
}

/* Forget everything before a jump. libvpx needs nothing: a key frame starts afresh. */
void vd_flush(struct vd_decoder *d)
{
    if (d->codec == VD_AV1) {
        dav1d_data_unref(&d->data);
        dav1d_flush(d->av1);
    }
}

int vd_send(struct vd_decoder *d, const uint8_t *packet, size_t size, int64_t time)
{
    if (size == 0 || size > INT32_MAX) return VD_DAMAGED;
    if (d->codec == VD_AV1) {
        dav1d_data_unref(&d->data);
        uint8_t *copy = dav1d_data_create(&d->data, size);
        if (!copy) return VD_NO_MEMORY;
        memcpy(copy, packet, size);
        d->data.m.timestamp = time;
        return VD_OK;
    }
    d->iter = NULL;
    d->time = time;
    vpx_codec_stream_info_t info = { .sz = sizeof(info) };
    if (vpx_codec_peek_stream_info(vpx_interface(d->codec), packet, size, &info) == VPX_CODEC_OK &&
        (uint64_t)info.w * info.h > MAX_PIXELS)
        return VD_TOO_LARGE;
    switch (vpx_codec_decode(&d->vpx, packet, size, NULL, 0)) {
    case VPX_CODEC_OK: return VD_OK;
    case VPX_CODEC_MEM_ERROR: return VD_NO_MEMORY;
    default: return VD_DAMAGED;
    }
}

static int next_av1(struct vd_decoder *d, struct vd_picture *out)
{
    dav1d_picture_unref(&d->shown);
    for (;;) {
        int err = dav1d_get_picture(d->av1, &d->shown);
        if (err == 0) break;
        if (err != DAV1D_ERR(EAGAIN)) return from_dav1d(err);
        if (d->data.sz == 0) return VD_NONE;
        err = dav1d_send_data(d->av1, &d->data);
        if (err != 0 && err != DAV1D_ERR(EAGAIN)) {
            dav1d_data_unref(&d->data);
            return from_dav1d(err);
        }
    }
    const Dav1dPicture *p = &d->shown;
    *out = (struct vd_picture) {
        .plane = { p->data[0], p->data[1], p->data[2] },
        .stride = { p->stride[0], p->stride[1] },
        .time = p->m.timestamp,
        .width = p->p.w,
        .height = p->p.h,
        .bits = p->p.bpc,
        .half_width = p->p.layout == DAV1D_PIXEL_LAYOUT_I420 || p->p.layout == DAV1D_PIXEL_LAYOUT_I422,
        .half_height = p->p.layout == DAV1D_PIXEL_LAYOUT_I420,
        .matrix = p->seq_hdr->mtrx,
        .full_range = p->seq_hdr->color_range,
    };
    if (p->p.layout == DAV1D_PIXEL_LAYOUT_I400) out->plane[1] = out->plane[2] = NULL;
    return VD_OK;
}

static int next_vpx(struct vd_decoder *d, struct vd_picture *out)
{
    /* H.273 numbers for unknown, BT.601, BT.709, SMPTE 170M, SMPTE 240M, BT.2020, reserved, sRGB */
    static const uint8_t matrix[] = { 2, 6, 1, 6, 7, 9, 2, 0 };
    const vpx_image_t *p = vpx_codec_get_frame(&d->vpx, &d->iter);
    if (!p) return VD_NONE;
    *out = (struct vd_picture) {
        .plane = { p->planes[VPX_PLANE_Y], p->planes[VPX_PLANE_U], p->planes[VPX_PLANE_V] },
        .stride = { p->stride[VPX_PLANE_Y], p->stride[VPX_PLANE_U] },
        .time = d->time,
        .width = p->d_w,
        .height = p->d_h,
        .bits = p->fmt & VPX_IMG_FMT_HIGHBITDEPTH ? p->bit_depth : 8,
        .half_width = p->x_chroma_shift,
        .half_height = p->y_chroma_shift,
        .matrix = d->codec == VD_VP8 ? 6 : matrix[p->cs & 7],
        .full_range = p->range == VPX_CR_FULL_RANGE,
    };
    return VD_OK;
}

/* The next finished picture. It stays valid until the next call of any function here. */
int vd_next(struct vd_decoder *d, struct vd_picture *out)
{
    return d->codec == VD_AV1 ? next_av1(d, out) : next_vpx(d, out);
}
