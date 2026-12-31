/* libvpx times itself in builds that never run here. */
#pragma once
#include <stddef.h>
struct timeval {
    long tv_sec, tv_usec;
};

static inline int gettimeofday(struct timeval *now, void *zone)
{
    now->tv_sec = now->tv_usec = 0;
    return 0;
}
