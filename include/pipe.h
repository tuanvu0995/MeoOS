/* pipe.h - a bounded byte pipe in the kernel (kernel/pipe.c): the pipelines of the shell ("a | b") and pipe2()
 * of processes use the same object.
 *
 * The buffer is either part of the pipe's own heap block (small pipes) or a ring of separate pages that exist
 * only as long as the pipe.
 *
 * A pipe counts the holders of its two ends. It starts with one reader and one writer. pipe_close() gives one
 * up and says when nobody is left; only then may pipe_free() be called (by a holder that knows that no task
 * still uses the pipe). Every call may be made from any task. A task that is killed while it waits in
 * pipe_read() or pipe_write() holds nothing and needs no cleanup beyond closing its end. */
#pragma once
#include "kernel.h"

#define PIPE_PAGE      4096u
#define PIPE_MAX_PAGES 16               /* 64 KB */

struct pipe {
    uint32_t size;                  /* capacity in bytes, a power of two */
    uint32_t head, tail;            /* free-running: written and read so far */
    uint32_t readers, writers;      /* holders of each end; 16 bits would wrap: a program may open a named pipe
                                       more often than that */
    volatile uint8_t broken;        /* no reader is left (struct tty 'gone' points here) */
    void (*free_page)(void *);      /* paged: gives a page back; NULL: the buffer follows the struct */
    char *page[PIPE_MAX_PAGES];
};

struct pipe *pipe_new(uint32_t size);           /* a power of two up to PIPE_PAGE, in one heap block; NULL: no memory */
/* size: a power of two, at least PIPE_PAGE and at most PIPE_MAX_PAGES of them, taken one page at a time from
 * alloc_page (which may answer NULL) and given back with free_page. NULL: no memory. */
struct pipe *pipe_new_paged(uint32_t size, void *(*alloc_page)(void), void (*free_page)(void *));
void pipe_free(struct pipe *p);
void pipe_open(struct pipe *p, bool writer);    /* one more holder of that end */
bool pipe_close(struct pipe *p, bool writer);   /* one holder less; true: nobody holds either end */
/* At least one byte, up to n. Waits while the pipe is empty and a writer is left (or returns -C3_EAGAIN with
 * nonblock). 0: empty and no writer left. */
long pipe_read(struct pipe *p, void *buf, size_t n, bool nonblock);
/* All n bytes, waiting for room; with nonblock what fits now, or -C3_EAGAIN. -C3_EPIPE when no reader is left
 * (after a part was written: that count; the next call gets the error). Writes of several writers may mix. */
long pipe_write(struct pipe *p, const void *buf, size_t n, bool nonblock);
/* Bytes that can be read now; 1 also at the end of the data, where one read tells so */
int  pipe_avail(const struct pipe *p);
/* What that end is ready for, as POLL* bits (poll.h). Changes are announced with poll_notify(p). */
unsigned pipe_poll(const struct pipe *p, bool writer);
