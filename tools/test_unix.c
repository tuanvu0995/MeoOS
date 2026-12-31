/* Host test for the queues behind AF_UNIX sockets (proc/unix_core.c). Run by tools/unix-test.sh. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "unix_core.h"

static int fails, checks;
#define CHECK(cond) do { checks++; if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); fails++; } } while (0)

static struct ux_world w;
static struct ux_list dropped;
static int live_msgs, released;             /* messages not yet freed; descriptors given back */

/* What the kernel side does: message, descriptors and data in one block */
static struct ux_msg *msg(const char *text, struct ux_sock *const *pass, uint32_t nfds)
{
    uint32_t len = (uint32_t)strlen(text);
    struct ux_msg *m = malloc(sizeof(*m) + nfds * sizeof(struct ux_right) + len);
    struct ux_right *fds = (struct ux_right *)(m + 1);
    *m = (struct ux_msg){ .len = len, .nfds = nfds, .fds = fds, .data = (uint8_t *)(fds + nfds) };
    memcpy(fds + nfds, text, len);
    for (uint32_t i = 0; i < nfds; i++) {
        fds[i] = (struct ux_right){ .sock = pass ? pass[i] : NULL };
        if (fds[i].sock) ux_ref(fds[i].sock);
    }
    live_msgs++;
    return m;
}

/* What a failed send leaves to the caller, and what a dropped message needs */
static void discard(struct ux_msg *m)
{
    for (uint32_t i = 0; i < m->nfds; i++) {
        released++;
        if (m->fds[i].sock && ux_put(&w, m->fds[i].sock, &dropped)) free(m->fds[i].sock);
    }
    free(m);
    live_msgs--;
}

static void drain(void) { struct ux_msg *m; while ((m = ux_pop(&dropped))) discard(m); }

static void pair(struct ux_sock **a, struct ux_sock **b, int type)
{
    *a = malloc(sizeof(**a));
    *b = malloc(sizeof(**b));
    ux_pair(&w, *a, *b, type);
}

static void put(struct ux_sock *s)
{
    if (ux_put(&w, s, &dropped)) free(s);
    drain();
}

static long send_text(struct ux_sock *s, const char *text, struct ux_sock *const *pass, uint32_t nfds)
{
    struct ux_msg *m = msg(text, pass, nfds);
    long r = ux_send(&w, s, m);
    if (r < 0 || (s->type == UX_STREAM && !m->len)) discard(m);
    drain();
    return r;
}

static char in[UX_QUEUE_BYTES];
static struct ux_right got[UX_MSG_FDS];
static uint32_t ngot;
static int flags;

static long recv_some(struct ux_sock *s, size_t n, uint32_t max_fds, bool peek)
{
    memset(in, 0, 64);
    long r = ux_recv(&w, s, in, n, peek, got, max_fds, &ngot, &flags, &dropped);
    drain();
    return r;
}

static void release_got(void)
{
    for (uint32_t i = 0; i < ngot; i++)
        if (got[i].sock) put(got[i].sock);
    ngot = 0;
}

static void test_stream(void)
{
    struct ux_sock *a, *b;
    pair(&a, &b, UX_STREAM);
    CHECK(recv_some(b, 10, 0, false) == -11);
    CHECK(ux_poll(b) == UX_POLLOUT);
    CHECK(send_text(a, "hello ", NULL, 0) == 6 && send_text(a, "world", NULL, 0) == 5);
    CHECK(ux_poll(b) == (UX_POLLIN | UX_POLLOUT));
    CHECK(recv_some(b, 3, 0, true) == 3 && !strcmp(in, "hel"));
    CHECK(recv_some(b, 64, 0, false) == 11 && !strcmp(in, "hello world"));      /* a stream merges messages */
    CHECK(send_text(a, "abcdef", NULL, 0) == 6);
    CHECK(recv_some(b, 4, 0, false) == 4 && recv_some(b, 4, 0, false) == 2 && !strcmp(in, "ef"));
    CHECK(b->bytes == 0 && b->msgs == 0);
    CHECK(send_text(a, "", NULL, 0) == 0 && b->msgs == 0);
    CHECK(send_text(a, "", NULL, 1) == -22);

    /* full: by bytes */
    static char big[UX_QUEUE_BYTES + 1];
    memset(big, 'x', UX_QUEUE_BYTES);
    CHECK(send_text(a, big, NULL, 0) == UX_QUEUE_BYTES);
    CHECK(ux_room(a) == 0 && !(ux_poll(a) & UX_POLLOUT) && send_text(a, "y", NULL, 0) == -11);
    CHECK(recv_some(b, sizeof(in), 0, false) == UX_QUEUE_BYTES && ux_room(a) == UX_QUEUE_BYTES);
    /* and by number of messages */
    for (unsigned i = 0; i < UX_QUEUE_MSGS; i++) CHECK(send_text(a, "z", NULL, 0) == 1);
    CHECK(ux_room(a) == 0 && send_text(a, "z", NULL, 0) == -11);

    ux_shutdown(&w, a, UX_SHUT_SEND, &dropped);
    CHECK(send_text(a, "n", NULL, 0) == -32);
    CHECK(recv_some(b, sizeof(in), 0, false) == UX_QUEUE_MSGS);     /* what was sent is still read */
    CHECK(recv_some(b, 8, 0, false) == 0 && (ux_poll(b) & UX_RDHUP));
    CHECK(send_text(b, "back", NULL, 0) == 4 && recv_some(a, 8, 0, false) == 4);
    put(b);
    CHECK(a->peer == NULL && send_text(a, "n", NULL, 0) == -32 && recv_some(a, 8, 0, false) == 0);
    CHECK((ux_poll(a) & (UX_POLLHUP | UX_POLLIN)) == (UX_POLLHUP | UX_POLLIN));
    put(a);
}

static void test_seqpacket(void)
{
    struct ux_sock *a, *b;
    pair(&a, &b, UX_SEQPACKET);
    CHECK(send_text(a, "first", NULL, 0) == 5 && send_text(a, "", NULL, 0) == 0 && send_text(a, "third", NULL, 0) == 5);
    CHECK(recv_some(b, 64, 0, false) == 5 && !flags);
    CHECK(recv_some(b, 64, 0, false) == 0 && b->msgs == 1);
    CHECK(recv_some(b, 2, 0, false) == 2 && flags == UX_TRUNC && b->msgs == 0 && b->bytes == 0);
    put(a);
    put(b);
}

static void test_rights(void)
{
    struct ux_sock *a, *b, *c, *d;
    pair(&a, &b, UX_STREAM);
    pair(&c, &d, UX_STREAM);
    struct ux_sock *both[2] = { c, d };

    /* data before the descriptors is read with them; what follows is not */
    CHECK(send_text(a, "ab", NULL, 0) == 2 && send_text(a, "cd", both, 2) == 2 && send_text(a, "ef", NULL, 0) == 2);
    CHECK(c->refs == 2 && c->inflight == 1 && w.inflight == 2);
    CHECK(recv_some(b, 64, 4, true) == 4 && ngot == 0);             /* a peek gives no descriptors */
    CHECK(recv_some(b, 64, 4, false) == 4 && !strcmp(in, "abcd") && ngot == 2 && got[0].sock == c && !flags);
    CHECK(c->refs == 2 && c->inflight == 0 && w.inflight == 0);
    release_got();
    CHECK(c->refs == 1);
    CHECK(recv_some(b, 64, 4, false) == 2 && !strcmp(in, "ef") && ngot == 0);

    /* read in two halves: the descriptors come with the first */
    CHECK(send_text(a, "gh", both, 1) == 2);
    CHECK(recv_some(b, 1, 4, false) == 1 && ngot == 1);
    release_got();
    CHECK(recv_some(b, 1, 4, false) == 1 && ngot == 0 && c->refs == 1);

    /* no room for all of them, in a partial read: the rest is released when the data is gone */
    int before = released;
    CHECK(send_text(a, "ij", both, 2) == 2);
    CHECK(recv_some(b, 1, 1, false) == 1 && ngot == 1 && flags == UX_CTRUNC);
    release_got();
    CHECK(released == before && w.inflight == 0 && d->inflight == 0 && d->refs == 2);
    CHECK(recv_some(b, 1, 1, false) == 1 && ngot == 0 && released == before + 1 && d->refs == 1);

    /* limits */
    struct ux_sock *many[UX_MSG_FDS + 1] = { 0 };
    CHECK(send_text(a, "k", many, UX_MSG_FDS + 1) == -109);
    for (unsigned i = 0; i < UX_INFLIGHT_MAX / UX_MSG_FDS; i++) CHECK(send_text(a, "k", many, UX_MSG_FDS) == 1);
    CHECK(send_text(a, "k", many, 1) == -109);
    ux_shutdown(&w, b, UX_SHUT_RECV, &dropped);                     /* drops what waits */
    drain();
    CHECK(w.inflight == 0 && send_text(a, "k", NULL, 0) == -32);

    put(a);
    put(b);
    put(c);
    put(d);
}

static void test_cycles(void)
{
    struct ux_sock *a, *b, *c, *d;
    /* a socket sent over its own pair, then closed: nobody can reach it */
    pair(&a, &b, UX_STREAM);
    CHECK(send_text(a, "x", &b, 1) == 1);
    put(a);
    put(b);
    CHECK(w.all != NULL);
    ux_gc(&w, &dropped);
    drain();
    CHECK(w.all == NULL && w.inflight == 0);

    /* two pairs holding each other */
    pair(&a, &b, UX_STREAM);
    pair(&c, &d, UX_STREAM);
    CHECK(send_text(a, "x", &d, 1) == 1 && send_text(c, "x", &b, 1) == 1);
    /* b waits in d's queue and d in b's; while a process still holds one of them, nothing is touched */
    put(a);
    put(c);
    put(d);
    ux_gc(&w, &dropped);
    drain();
    CHECK(b->msgs == 1 && w.inflight == 2 && recv_some(b, 4, 4, true) == 1);
    put(b);
    ux_gc(&w, &dropped);
    drain();
    CHECK(w.all == NULL && w.inflight == 0);
}

static void test_budget(void)
{
    struct ux_sock *a, *b, *c, *d;
    pair(&a, &b, UX_STREAM);
    pair(&c, &d, UX_SEQPACKET);
    w.budget = 1000;
    static char big[8000];
    memset(big, 'x', sizeof(big) - 1);
    CHECK(send_text(a, big, NULL, 0) == (long)sizeof(big) - 1);     /* under the budget when it was sent */
    CHECK(w.bytes >= 1000 && ux_room(a) == 0 && !(ux_poll(a) & UX_POLLOUT));
    CHECK(send_text(a, "y", NULL, 0) == -11);                       /* its queue is not empty */
    CHECK(ux_room(c) == UX_SMALL && send_text(c, big, NULL, 0) == -105);
    CHECK(send_text(c, "small", NULL, 0) == 5 && send_text(c, "more", NULL, 0) == -11);
    CHECK(recv_some(b, sizeof(in), 0, false) == (long)sizeof(big) - 1);
    CHECK(recv_some(d, 64, 0, false) == 5 && w.bytes == 0 && ux_room(a) == UX_QUEUE_BYTES);
    w.budget = 0;
    put(a);
    put(b);
    put(c);
    put(d);
}

static void test_many(void)
{
    struct ux_sock *s[16][2];
    for (int i = 0; i < 16; i++) pair(&s[i][0], &s[i][1], UX_STREAM);
    CHECK(w.inflight_socks == 0);
    for (int i = 0; i < 16; i += 2) put(s[i][1]);                   /* out of the middle of the list */
    for (int i = 0; i < 16; i += 2) put(s[i][0]);
    int left = 0;
    for (struct ux_sock *x = w.all; x; x = x->next) left += !x->next || x->next->prev == x;
    CHECK(left == 16);
    for (int i = 1; i < 16; i += 2) { put(s[i][0]); put(s[i][1]); }
    CHECK(w.all == NULL);
}

/* Datagrams: lone sockets that send by name, and a pair; a closed sender does not end the reader */
static void test_dgram(void)
{
    struct ux_sock *a = malloc(sizeof(*a)), *b = malloc(sizeof(*b)), *c, *d;
    ux_init(&w, a, UX_DGRAM);
    ux_init(&w, b, UX_DGRAM);
    CHECK(recv_some(b, 64, 0, false) == -11 && ux_poll(b) == UX_POLLOUT);
    struct ux_msg *m = msg("to b", NULL, 0);
    CHECK(ux_send_to(&w, a, b, m) == 4 && ux_room_to(a, b) == UX_QUEUE_BYTES - 4);
    CHECK(send_text(a, "no peer", NULL, 0) == -32);
    CHECK(recv_some(b, 2, 0, false) == 2 && flags == UX_TRUNC && b->msgs == 0);
    put(a);
    CHECK(recv_some(b, 64, 0, false) == -11 && !(ux_poll(b) & UX_POLLHUP));
    put(b);
    pair(&c, &d, UX_DGRAM);
    CHECK(send_text(c, "", NULL, 0) == 0 && send_text(c, "x", NULL, 0) == 1);
    CHECK(recv_some(d, 64, 0, false) == 0 && recv_some(d, 64, 0, false) == 1);
    put(c);
    CHECK(recv_some(d, 64, 0, false) == -11);
    put(d);
}

int main(void)
{
    test_budget();
    test_many();
    test_stream();
    test_seqpacket();
    test_dgram();
    test_rights();
    test_cycles();
    CHECK(w.all == NULL && w.inflight == 0 && w.inflight_socks == 0 && w.bytes == 0 && live_msgs == 0);
    printf("unix: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
