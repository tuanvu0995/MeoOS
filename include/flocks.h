/* flocks.h - advisory file locks (fs/locks.c): the record locks of fcntl() and the locks of flock(). Both are
 * about a file, named by its node (vfs_node()), and both are only advice: nothing here stops a read or a write.
 *
 * Record locks belong to a process and cover a range of bytes; a process drops all it has on a file when it
 * closes any descriptor of it. A flock() covers the whole file, belongs to the open file, and goes with its last
 * descriptor. The two kinds do not see each other, as on Linux. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define LOCK_TABLE      256                     /* locks in the whole system (-ENOLCK) */
#define LOCK_TO_END     UINT64_MAX              /* a range that reaches whatever the end will be */

enum { LOCK_RECORD, LOCK_FILE };                /* kind: fcntl(), flock() */
enum { LOCK_SHARED, LOCK_EXCLUSIVE, LOCK_NONE };

struct lock_req {
    uint32_t node;                              /* vfs_node(); not 0 */
    uint8_t  kind, type;
    uint64_t start, end;                        /* first and last byte */
    uint64_t owner;                             /* who holds it: the same number never conflicts with itself */
    int      pid;                               /* to be told (F_GETLK) */
};

/* Take, change or give back (LOCK_NONE) a lock. 0, -EAGAIN (held by another, wait false), -EDEADLK (a record
 * lock whose holder waits, directly or through others, for the caller), -ENOLCK, -EINTR. */
int  lock_set(const struct lock_req *r, bool wait);
/* The first lock that stands in the way of r, written over r; type LOCK_NONE if none does */
void lock_test(struct lock_req *r);
/* Give back every lock of that kind and owner, on one node or (node 0) on all */
void lock_drop(int kind, uint64_t owner, uint32_t node);
