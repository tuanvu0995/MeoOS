/* unix_core.h - the queues behind AF_UNIX sockets (proc/unix_core.c): connected pairs of stream or seqpacket
 * sockets that carry bytes and descriptors (SCM_RIGHTS).
 *
 * Pure logic: it allocates nothing, never sleeps, takes no lock and calls nothing, so it also builds on the
 * host (tools/test_unix.c). The caller does all of that:
 *   - one lock around every call for one `struct ux_world`;
 *   - memory for sockets and messages, and waking whoever waits after a call that changed something;
 *   - taking a reference on a descriptor before it is queued and giving it back when a message is dropped.
 * A call that drops messages puts them on a `dropped` list. The caller releases their descriptors afterwards
 * (which may drop more sockets onto the same list: a loop, not a recursion) and frees them.
 *
 * References: `refs` counts the holders of a socket, `inflight` those of them that are queued messages. A socket
 * with refs == inflight can only be reached through a queue; ux_gc() finds those that no process can reach any
 * more (sockets sent over each other) and empties them. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define UX_QUEUE_BYTES  65536u      /* data waiting in one direction */
#define UX_QUEUE_MSGS   256u        /* messages waiting in one direction */
#define UX_MSG_FDS      32u         /* descriptors in one message */
#define UX_INFLIGHT_MAX 256u        /* descriptors queued in all sockets together */
#define UX_BUDGET       (4u << 20)  /* bytes queued in all sockets together before each queue is kept short */
#define UX_SMALL        4096u       /* what an empty queue still takes when the budget is used up */
#define UX_MSG_COST     64u         /* counted against the budget for a message besides its data */

enum { UX_STREAM = 1, UX_DGRAM = 2, UX_SEQPACKET = 5 };                   /* Linux's SOCK_* values */
enum { UX_SHUT_RECV = 1, UX_SHUT_SEND = 2 };
enum { UX_TRUNC = 1, UX_CTRUNC = 2 };                       /* what ux_recv() could not deliver */

struct ux_sock;

/* A descriptor on its way: `obj` and `ops` are the caller's, `sock` is set when it is itself one of these */
struct ux_right { void *obj; const void *ops; uint32_t flags; uint8_t kind; struct ux_sock *sock; };

struct ux_msg {
    struct ux_msg   *next;
    uint32_t         len, done;     /* bytes of data, and how many of them were read */
    uint32_t         nfds;
    struct ux_right *fds;           /* nfds of them, in the caller's memory */
    const uint8_t   *data;
    bool             spent;         /* the descriptors were given or refused: what is left is only to release */
    const char      *from;          /* the sender's name, for recvfrom(); the caller's, NULL: none */
};

struct ux_list { struct ux_msg *head, *tail; };

struct ux_sock {
    struct ux_sock *peer;           /* NULL: the other end is closed */
    struct ux_list  queue;          /* what this socket has to read */
    uint32_t        bytes, msgs;    /* in that queue */
    uint32_t        refs, inflight;
    uint8_t         type, shut;     /* UX_STREAM, UX_DGRAM or UX_SEQPACKET; UX_SHUT_* */
    bool            marked;         /* ux_gc() */
    struct ux_world *world;
    struct ux_sock *next, *prev;    /* all sockets of the world */
    struct ux_sock *gc_next;        /* ux_gc()'s work list */
};

struct ux_world {
    struct ux_sock *all;
    uint32_t inflight;              /* descriptors queued */
    uint32_t inflight_socks;        /* of those, sockets: without any there is no cycle for ux_gc() to find */
    uint32_t bytes;                 /* counted against the budget now */
    uint32_t budget;                /* 0: UX_BUDGET */
};

/* A socket in the caller's memory with one reference, connected to nothing */
void  ux_init(struct ux_world *w, struct ux_sock *s, int type);
/* Make two of them each other's peer */
void  ux_connect(struct ux_sock *a, struct ux_sock *b);
/* Two connected sockets in the caller's memory, each with one reference */
void  ux_pair(struct ux_world *w, struct ux_sock *a, struct ux_sock *b, int type);
/* Bytes a message sent from s may carry now: 0 when the other end has no room or is closed */
uint32_t ux_room(const struct ux_sock *s);
uint32_t ux_room_to(const struct ux_sock *s, const struct ux_sock *to);     /* the same, to a socket by its name */
/* Queue m for the other end. On success it belongs to the queue: its length, or
 *   -EPIPE (32)         the other end is closed or does not read, or s was shut for sending
 *   -EAGAIN (11)        no room now
 *   -ENOBUFS (105)      a seqpacket message over UX_SMALL while the budget of all queues is used up
 *   -EMSGSIZE (90)      more than a message can ever hold
 *   -ETOOMANYREFS (109) too many descriptors in one message, or queued in all
 * A stream message of no bytes is not queued and cannot carry descriptors (-EINVAL, 22). */
long  ux_send(struct ux_world *w, struct ux_sock *s, struct ux_msg *m);
long  ux_send_to(struct ux_world *w, struct ux_sock *s, struct ux_sock *to, struct ux_msg *m);
/* Read into buf. A stream reads across messages and stops after one that carried descriptors; a seqpacket
 * socket reads exactly one message and sets UX_TRUNC when it did not fit. Descriptors are copied into fds
 * (room for max_fds; the rest stay with the message, which is dropped, and UX_CTRUNC is set). peek: nothing is
 * taken and no descriptors are given. Returns the bytes, 0 at the end of the data, or -EAGAIN. */
long  ux_recv(struct ux_world *w, struct ux_sock *s, void *buf, size_t n, bool peek,
              struct ux_right *fds, uint32_t max_fds, uint32_t *nfds, int *flags, struct ux_list *dropped);
void  ux_shutdown(struct ux_world *w, struct ux_sock *s, int how, struct ux_list *dropped);  /* UX_SHUT_* bits */
bool  ux_ref(struct ux_sock *s);
/* One reference less. True: that was the last one, s is out of the world and the caller frees it. */
bool  ux_put(struct ux_world *w, struct ux_sock *s, struct ux_list *dropped);
/* Empty the queues of sockets that nothing but their own queues refers to */
void  ux_gc(struct ux_world *w, struct ux_list *dropped);
/* The first message of a dropped list, taken off it, or NULL */
struct ux_msg *ux_pop(struct ux_list *l);
/* What s is ready for, as POLL* bits (poll.h); UX_RDHUP is Linux's POLLRDHUP */
#define UX_POLLIN   0x001u
#define UX_POLLOUT  0x004u
#define UX_POLLHUP  0x010u
#define UX_RDHUP    0x2000u
unsigned ux_poll(const struct ux_sock *s);
