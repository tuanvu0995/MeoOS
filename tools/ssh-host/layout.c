/* Sizes and offsets of the library's structures as the C compiler sees them, for the host test of the Rust
 * binding (rust/meokit/src/ssh.rs, layout()): the two lists must be equal, entry by entry. */
#include <stddef.h>
#include "kernel.h"
#include "ssh.h"

const size_t ssh_layout[12] = {
    sizeof(struct ssh_transport),
    offsetof(struct ssh_transport, ctx),
    offsetof(struct ssh_transport, closed),
    offsetof(struct ssh_transport, rekeys),
    offsetof(struct ssh_transport, payload),
    offsetof(struct ssh_transport, in),
    sizeof(struct ssh_conn),
    offsetof(struct ssh_conn, ch),
    offsetof(struct ssh_conn, last_rx),
    sizeof(struct ssh_chan),
    offsetof(struct ssh_chan, exit_status),
    offsetof(struct ssh_chan, consumed),
};
