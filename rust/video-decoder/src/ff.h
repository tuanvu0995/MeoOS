/* What the decoder program asks of FFmpeg (ff.c). One codec for the life of the process. src/lib.rs repeats these
 * declarations. */
#pragma once
#include <stdint.h>

/* What ff_receive() gave. The planes and samples are FFmpeg's or the glue's own until the next call. */
struct ff_output {
    int64_t time;
    /* a picture */
    int32_t width, height, bits, matrix, full_range;
    const uint8_t *plane[3];
    int32_t stride[3];
    /* sound: interleaved 16-bit stereo */
    int32_t rate, frames;
    const int16_t *samples;
};

/* Errors are the numbers of video_core::codec::CodecError, negated. */
enum { FF_DAMAGED = 1, FF_TOO_LARGE = 2, FF_NO_MEMORY = 3, FF_UNSUPPORTED = 4, FF_VERSION = 5 };

/* 0 when the libraries are of the major versions this was built for, else -FF_VERSION. */
int ff_check_version(void);
/* Open the codec (1 H.264, 2 H.265, 3 AAC) with the container's set-up data. 0 or an error. */
int ff_open(int codec, const uint8_t *config, int config_len, int threads, int64_t max_pixels, int *rate);
/* One packet; data NULL drains at the end of the film. 0, 1 when output has to be taken first, or an error. */
int ff_send(const uint8_t *data, int len, int64_t time);
/* 1 with `out` filled, 0 when there is nothing more, or an error. */
int ff_receive(struct ff_output *out);
void ff_flush(void);
