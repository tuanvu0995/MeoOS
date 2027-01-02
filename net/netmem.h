/* The memory of the network stack: every allocation of lwIP (frames, queued and unacknowledged data, control
 * blocks) is counted against one limit, so that no number of connections can take the kernel heap. The limit
 * scales with the RAM; nothing is reserved. See docs/network/network.md, "Buffers and memory". */
#pragma once
#include <stddef.h>
#include <stdbool.h>

void netmem_init(void);                 /* sets the limit from the size of the kernel heap */
bool netmem_tight(void);                /* more than half is in use: senders wait, so that frames still arrive */
void *netmem_alloc(size_t n);           /* NULL when the limit would be passed */
void *netmem_calloc(size_t count, size_t size);
void netmem_free(void *p);
