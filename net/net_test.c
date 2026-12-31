/* TEST CODE, only in kernels built with `make TESTS=1` (-DC3_TESTS): the shell command `sockrace`, for
 * tools/net-race-test.py. Two tasks wait in net_accept() on one socket, which processes cannot set up (no
 * descriptor is shared between them). Each takes one connection, says which one it is and ends; the command
 * ends when both are gone (a test ends the other one with `kill`). Empty in a normal build. */
#ifdef C3_TESTS
#include "c3os.h"
#include "net.h"
#include "netsock.h"

static int listener;

static void acceptor(void *arg)
{
    int c = net_accept(listener, NULL, NULL);
    if (c < 0) return;
    const char *who = arg;
    net_send(c, who, strlen(who), 0);
    net_close(c);
}

APP_STACK(sockrace, "<port>", "test: two tasks accept on one socket (TESTS build only)", 8192)
{
    static const char *const names[2] = { "accept-a", "accept-b" };
    struct sockaddr_in at;
    int id[2];
    uint32_t serial[2];
    int on = 1;
    if (argc != 2) { printf("usage: sockrace <port>\n"); return 2; }
    memset(&at, 0, sizeof(at));
    at.sin_family = AF_INET;
    at.sin_port = lwip_htons((uint16_t)atoi(argv[1]));
    listener = net_socket(AF_INET, SOCK_STREAM, 0);
    if (listener >= 0) lwip_setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));   /* a second run */
    if (listener < 0 || lwip_bind(listener, (struct sockaddr *)&at, sizeof(at)) || lwip_listen(listener, 4)) {
        printf("sockrace: cannot listen\n");
        if (listener >= 0) net_close(listener);
        return 1;
    }
    for (int i = 0; i < 2; i++) {
        irq_state_t f = arch_irq_save();                    /* the serial is read before the task can end */
        id[i] = task_create(names[i], acceptor, (void *)names[i], 8192, 2, NULL);
        serial[i] = id[i] >= 0 ? tasks[id[i]].serial : 0;
        arch_irq_restore(f);
    }
    printf("sockrace: listening\n");
    while ((id[0] >= 0 && task_alive(id[0], serial[0])) || (id[1] >= 0 && task_alive(id[1], serial[1]))) task_sleep(50);
    net_close(listener);
    printf("sockrace: done\n");
    return 0;
}
#endif
