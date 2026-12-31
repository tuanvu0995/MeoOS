/* The only file that knows FFmpeg's structures; built against the headers in third_party/ffmpeg-headers, which are
 * those of the libraries it is loaded with (checked by ff_check_version). It opens exactly H.264, H.265 and AAC, by
 * codec id, and never a demuxer, a parser, a protocol or a filter. */
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/mem.h>
#include <libavutil/avutil.h>
#include <libavutil/log.h>
#include <string.h>
#include "ff.h"

/* most frames of sound that one decoded frame may hold (AAC: 1024, with band replication 2048) */
#define SOUND_MAX 8192

static AVCodecContext *context;
static AVFrame *frame;
static AVPacket *packet;
static int16_t mixed[SOUND_MAX * 2];
/* the frame that was handed out by the last ff_receive() is still held */
static int held;

int ff_check_version(void)
{
    if (avcodec_version() >> 16 != LIBAVCODEC_VERSION_MAJOR || avutil_version() >> 16 != LIBAVUTIL_VERSION_MAJOR)
        return -FF_VERSION;
    return 0;
}

static int failure(int e)
{
    return e == AVERROR(ENOMEM) ? -FF_NO_MEMORY : -FF_DAMAGED;
}

int ff_open(int codec, const uint8_t *config, int config_len, int threads, int64_t max_pixels, int *rate)
{
    static const enum AVCodecID ids[] = { AV_CODEC_ID_H264, AV_CODEC_ID_HEVC, AV_CODEC_ID_AAC };
    if (context || codec < 1 || codec > 3) return -FF_UNSUPPORTED;
    /* what a damaged file makes the libraries say goes nowhere */
    av_log_set_level(AV_LOG_QUIET);
    const AVCodec *found = avcodec_find_decoder(ids[codec - 1]);
    if (!found) return -FF_UNSUPPORTED;
    context = avcodec_alloc_context3(found);
    frame = av_frame_alloc();
    packet = av_packet_alloc();
    if (!context || !frame || !packet) return -FF_NO_MEMORY;
    if (config_len > 0) {
        context->extradata = av_mallocz((size_t)config_len + AV_INPUT_BUFFER_PADDING_SIZE);
        if (!context->extradata) return -FF_NO_MEMORY;
        memcpy(context->extradata, config, (size_t)config_len);
        context->extradata_size = config_len;
    }
    context->thread_count = threads;
    context->max_pixels = max_pixels;
    int e = avcodec_open2(context, found, NULL);
    if (e < 0) return failure(e);
    *rate = codec == 3 ? context->sample_rate : 0;
    return 0;
}

int ff_send(const uint8_t *data, int len, int64_t time)
{
    if (!context) return -FF_UNSUPPORTED;
    int e;
    if (data) {
        /* a packet of its own, with the padding the decoders read past the end of */
        if (len <= 0 || av_new_packet(packet, len) < 0) return len <= 0 ? -FF_DAMAGED : -FF_NO_MEMORY;
        memcpy(packet->data, data, (size_t)len);
        packet->pts = time;
        e = avcodec_send_packet(context, packet);
        av_packet_unref(packet);
    } else {
        e = avcodec_send_packet(context, NULL);
    }
    if (e == AVERROR(EAGAIN)) return 1;
    if (e == AVERROR_EOF) return 0;
    return e < 0 ? failure(e) : 0;
}

static int picture(struct ff_output *out)
{
    int full = frame->color_range == AVCOL_RANGE_JPEG;
    switch (frame->format) {
    case AV_PIX_FMT_YUV420P:
        out->bits = 8;
        break;
    case AV_PIX_FMT_YUVJ420P:
        out->bits = 8;
        full = 1;
        break;
    case AV_PIX_FMT_YUV420P10LE:
        out->bits = 10;
        break;
    default:
        return -FF_UNSUPPORTED;
    }
    out->width = frame->width;
    out->height = frame->height;
    out->full_range = full;
    out->matrix = frame->colorspace < 0 || frame->colorspace > 255 ? 2 : (int)frame->colorspace;
    for (int i = 0; i < 3; i++) {
        if (!frame->data[i] || frame->linesize[i] <= 0) return -FF_UNSUPPORTED;
        out->plane[i] = frame->data[i];
        out->stride[i] = frame->linesize[i];
    }
    return 1;
}

/* One sample of one channel as 16 bits, in any of the layouts a decoder of sound gives. */
static int sample(int channel, int at, int channels)
{
    int planar = av_sample_fmt_is_planar(frame->format);
    const uint8_t *data = frame->extended_data[planar ? channel : 0];
    int i = planar ? at : at * channels + channel;
    switch (frame->format) {
    case AV_SAMPLE_FMT_FLT:
    case AV_SAMPLE_FMT_FLTP: {
        float v = ((const float *)data)[i] * 32768.0f;
        return v >= 32767.0f ? 32767 : v <= -32768.0f ? -32768 : v == v ? (int)v : 0;
    }
    case AV_SAMPLE_FMT_S16:
    case AV_SAMPLE_FMT_S16P:
        return ((const int16_t *)data)[i];
    default:
        return 0;
    }
}

static int clip(int v)
{
    return v > 32767 ? 32767 : v < -32768 ? -32768 : v;
}

/* Stereo out of any layout: the front pair, plus the centre (which carries the speech of a film) and the sides or
 * rears at about -3 dB. */
static int sound(struct ff_output *out)
{
    int channels = frame->ch_layout.nb_channels, frames = frame->nb_samples;
    if (channels < 1 || channels > 16 || frames < 0 || frames > SOUND_MAX || frame->sample_rate <= 0)
        return -FF_UNSUPPORTED;
    int left = 0, right = channels > 1 ? 1 : 0, centre = -1, side_left = -1, side_right = -1;
    if (channels > 2) {
        centre = av_channel_layout_index_from_channel(&frame->ch_layout, AV_CHAN_FRONT_CENTER);
        side_left = av_channel_layout_index_from_channel(&frame->ch_layout, AV_CHAN_SIDE_LEFT);
        side_right = av_channel_layout_index_from_channel(&frame->ch_layout, AV_CHAN_SIDE_RIGHT);
        if (side_left < 0) side_left = av_channel_layout_index_from_channel(&frame->ch_layout, AV_CHAN_BACK_LEFT);
        if (side_right < 0) side_right = av_channel_layout_index_from_channel(&frame->ch_layout, AV_CHAN_BACK_RIGHT);
    }
    for (int i = 0; i < frames; i++) {
        int l = sample(left, i, channels), r = sample(right, i, channels);
        int c = centre >= 0 ? sample(centre, i, channels) * 181 / 256 : 0;
        if (side_left >= 0) l += sample(side_left, i, channels) * 181 / 256;
        if (side_right >= 0) r += sample(side_right, i, channels) * 181 / 256;
        mixed[2 * i] = (int16_t)clip(l + c);
        mixed[2 * i + 1] = (int16_t)clip(r + c);
    }
    out->rate = frame->sample_rate;
    out->frames = frames;
    out->samples = mixed;
    return 1;
}

int ff_receive(struct ff_output *out)
{
    if (!context) return -FF_UNSUPPORTED;
    if (held) av_frame_unref(frame);
    held = 0;
    int e = avcodec_receive_frame(context, frame);
    if (e == AVERROR(EAGAIN) || e == AVERROR_EOF) return 0;
    if (e < 0) return failure(e);
    held = 1;
    memset(out, 0, sizeof(*out));
    out->time = frame->pts;
    return context->codec_type == AVMEDIA_TYPE_AUDIO ? sound(out) : picture(out);
}

void ff_flush(void)
{
    if (context) avcodec_flush_buffers(context);
}
