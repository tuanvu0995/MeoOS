/* The two rules of a service's log file, with nothing of the kernel in them so that a test on the build
 * machine can check them (tools/svclog-test.sh): how much of a write is taken, and when the file is renamed.
 *  - At most SVC_LOG_WINDOW_BYTES are written per SVC_LOG_WINDOW_MS; the rest is dropped and counted, so a
 *    service that prints without end cannot wear out the flash.
 *  - A file that would grow past its limit is renamed first; one older file is kept. */
#pragma once
#include <stdint.h>
#include <stdbool.h>

#define SVC_LOG_WINDOW_MS    10000u
#define SVC_LOG_WINDOW_BYTES 32768u

struct svc_logrule { uint32_t start, used, dropped; };     /* the window in progress, and bytes not written */

/* How many of n bytes may be written at time 'now' (ticks, milliseconds; it may wrap) */
static inline uint32_t svc_log_admit(struct svc_logrule *r, uint32_t now, uint32_t n)
{
    if (now - r->start >= SVC_LOG_WINDOW_MS) { r->start = now; r->used = 0; }
    uint32_t room = SVC_LOG_WINDOW_BYTES - r->used, take = n < room ? n : room;
    r->used += take;
    r->dropped += n - take;
    return take;
}

/* Must a file of 'size' bytes be renamed before n more are added, with a limit of 'max'? */
static inline bool svc_log_rotates(uint32_t size, uint32_t n, uint32_t max)
{
    return size && (size > max || n > max - size);
}
