/* The small interface over libvpx's VP8 encoder, set up for recording a screen: one thread, no frames held
 * back, every picture given is either a packet at once or nothing. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "vpx/vp8cx.h"
#include "vpx/vpx_encoder.h"

struct ve_encoder {
    vpx_codec_ctx_t codec;
    vpx_image_t image;
};

struct ve_encoder *ve_open(int width, int height, int kbit_per_second)
{
    struct ve_encoder *e = calloc(1, sizeof(*e));
    vpx_codec_enc_cfg_t cfg;
    if (!e || vpx_codec_enc_config_default(vpx_codec_vp8_cx(), &cfg, 0) != VPX_CODEC_OK) goto fail;
    cfg.g_w = width;
    cfg.g_h = height;
    cfg.g_timebase.num = 1;
    cfg.g_timebase.den = 1000;          /* times are in milliseconds: the frame rate is whatever the screen does */
    cfg.g_threads = 1;
    cfg.g_lag_in_frames = 0;
    cfg.rc_target_bitrate = kbit_per_second;
    cfg.rc_end_usage = VPX_VBR;
    cfg.rc_dropframe_thresh = 0;
    cfg.rc_min_quantizer = 2;
    cfg.rc_max_quantizer = 48;
    cfg.kf_max_dist = 150;
    if (vpx_codec_enc_init(&e->codec, vpx_codec_vp8_cx(), &cfg, 0) != VPX_CODEC_OK) goto fail;
    vpx_codec_control(&e->codec, VP8E_SET_CPUUSED, -8);           /* real time: speed before size */
    vpx_codec_control(&e->codec, VP8E_SET_SCREEN_CONTENT_MODE, 1);
    vpx_codec_control(&e->codec, VP8E_SET_STATIC_THRESHOLD, 1);
    return e;
fail:
    free(e);
    return NULL;
}

/* Encode the I420 picture at planes y, u, v. 0: *packet, *size and *key describe what came out (size 0: nothing),
 * valid until the next call. -1: the encoder failed. */
int ve_encode(struct ve_encoder *e, int width, int height, uint8_t *y, uint8_t *u, uint8_t *v, int64_t time_ms,
              uint32_t duration_ms, int keyframe, const uint8_t **packet, size_t *size, int *key)
{
    if (!vpx_img_wrap(&e->image, VPX_IMG_FMT_I420, width, height, 1, y)) return -1;
    e->image.planes[VPX_PLANE_Y] = y;
    e->image.planes[VPX_PLANE_U] = u;
    e->image.planes[VPX_PLANE_V] = v;
    e->image.stride[VPX_PLANE_Y] = width;
    e->image.stride[VPX_PLANE_U] = e->image.stride[VPX_PLANE_V] = (width + 1) / 2;
    if (vpx_codec_encode(&e->codec, &e->image, time_ms, duration_ms, keyframe ? VPX_EFLAG_FORCE_KF : 0,
                         VPX_DL_REALTIME) != VPX_CODEC_OK)
        return -1;
    *size = 0;
    *key = 0;
    vpx_codec_iter_t iter = NULL;
    const vpx_codec_cx_pkt_t *p;
    while ((p = vpx_codec_get_cx_data(&e->codec, &iter))) {
        if (p->kind != VPX_CODEC_CX_FRAME_PKT) continue;
        *packet = p->data.frame.buf;
        *size = p->data.frame.sz;
        *key = (p->data.frame.flags & VPX_FRAME_IS_KEY) != 0;
    }
    return 0;
}

void ve_close(struct ve_encoder *e)
{
    if (!e) return;
    vpx_codec_destroy(&e->codec);
    free(e);
}
