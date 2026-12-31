/* The decoders' <limits.h> and what the VP8 encoder needs beyond it. */
#pragma once
#include_next <limits.h>
#define SHRT_MIN (-SHRT_MAX - 1)
