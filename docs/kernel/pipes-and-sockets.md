# Pipes and sockets

Which code moves the bytes between two tasks, or between a process and the network. It assumes
[system-call-path.md](system-call-path.md) and [futex-and-waiting.md](futex-and-waiting.md).

**Covers:** `kernel/pipe.c`, `proc/spawn.c` (`pipe2`, passing descriptors to a child), `shell/sh_pipe.c`,
`proc/unix.c`, `proc/unix_core.c`, `proc/sockmsg.c`, `net/net_syscalls.c`, `net/sock_inet.c`, `net/netsock.c`,
`net/sys_arch.c`, `net/netdev.c`, `drivers/vnet.c`. Change this page together with those files.

## Who calls whom

```mermaid
flowchart TB
    app["App: read, write, send, recv"] --> fd["Descriptor table<br/>struct fdops"]
    fd --> pipe["Pipe<br/>kernel/pipe.c"]
    fd --> ks["ksock_ops<br/>net/net_syscalls.c"]
    ks -- "struct sock_family" --> ux["AF_UNIX<br/>proc/unix.c"]
    ks -- "struct sock_family" --> in["AF_INET<br/>net/sock_inet.c"]
    ux --> core["Queues<br/>proc/unix_core.c"]
    in --> ns["net_* calls<br/>net/netsock.c"]
    kt["Kernel services<br/>sshd, httpd, ntp"] --> ns
    ns --> lwip["lwIP sockets and TCP/IP"]
    lwip --> nd["netdev<br/>net/netdev.c"]
    nd --> drv["virtio-net<br/>drivers/vnet.c"]
```

## Pipes

One object, `struct pipe` (`include/pipe.h`): a ring buffer, the number of holders of each end, and two
semaphores (`data`, `space`). Data and counters change with interrupts masked, at most one page at a time.

| Made by | Buffer | Used by |
|---|---|---|
| `pipe2` (`sys_pipe2`) | 64 KB in 16 pages of the page pool | processes, one `struct pipe_end` object per end |
| the shell, `a \| b` (`sh_run_pipeline`) | 4 KB in the pipe's heap block | one task per stage, behind a `struct tty` |

- `pipe_read` returns as soon as there is something, `0` when no writer is left.
- `pipe_write` writes everything, waiting for room. With no reader left it returns `-EPIPE`.
- A waiter sleeps in slices of 50 ms and looks again. `poll_notify(p)` tells `ppoll` and `epoll`.
- The last `pipe_close` returns true, and only then is the pipe freed. The shell frees its pipes when all
  stages are gone.
- **SIGPIPE.** For a `pipe2` pipe the process gets `-EPIPE`, and `SIGPIPE` only if it installed a handler
  (`signal_broken_pipe`). A program inside a shell pipeline is ended with code 128+13 at its next write to the
  terminal descriptor (`tty_write` in `proc/proc.c`).

## Local sockets

`socketpair(AF_UNIX, ...)` makes two connected sockets: stream, seqpacket or datagram. `socket` makes one alone;
`bind` gives it a name in the file system, a socket file (`VT_SOCK`, SenFS only), which `connect` finds again.
A stream or seqpacket `connect` puts a ready connected socket in the listener's backlog, which `accept` takes.
A datagram socket sends to a name (`sendto`, or the one `connect` chose), and `recvfrom` gives the sender's name.
No abstract names, no autobind.

- `proc/unix_core.c` is pure queue logic: no memory, no locks, no sleeping. It builds on the host
  (`tools/unix-test.sh`).
- `proc/unix.c` adds one `rmutex` for all sockets, memory, references, waiting and `poll_notify`.
- A send is copied into a message and queued **at the other socket**. `unix_wait` sleeps with `poll_sleep`,
  holding nothing, so the task can be ended there.

Sizes, limits and `MSG_*` behaviour: [syscall-design.md](syscall-design.md#local-sockets-socketpair-sendmsg-recvmsg).

## Passing descriptors

A descriptor can reach another process in two ways. Both take one reference on the object (`fdops.ref`):

- `C3_spawn` gives listed descriptors to the child (`take_fds` in `proc/spawn.c`).
- `sendmsg` with `SCM_RIGHTS` on a local socket (`proc/sockmsg.c`).

```mermaid
sequenceDiagram
    participant S as Sender
    participant M as proc/sockmsg.c
    participant U as proc/unix.c
    participant R as Receiver

    S->>M: sendmsg with descriptors
    M->>M: take(): fdops.ref on each
    M->>U: send_rights, queued as struct ux_msg
    R->>M: recvmsg
    M->>U: recv_rights
    U-->>M: data and objects
    M->>M: install(): proc_fd_install
    M-->>R: new descriptor numbers
```

An object without `fdops.ref` cannot travel: folders, network sockets, `epoll` instances, the window descriptor,
pseudo-terminal masters and audio devices. `sendmsg` also refuses the terminal.
Descriptors that are dropped with a message are closed by `release()`, and sockets that only hold each other are
collected by `ux_gc`.

## Network sockets

`net/net_syscalls.c` owns the descriptor, the permission check and the copying to and from the process. It finds
the family in the `sockfam` table ([network.md](../network/network.md#address-families)). `net/sock_inet.c` translates
Linux layouts and option numbers and calls lwIP.

Calls that can wait go through `net/netsock.c` (`net_recv`, `net_send`, `net_connect`, `net_accept`), which
never waits inside lwIP for more than 500 ms. That is why a task can be ended safely while it uses the network
([network.md](../network/network.md#ending-a-task-that-is-using-the-network)). Readiness reaches `poll_notify` because
`watch_events` wraps the netconn's callback. A socket's close is only noted (`net_close_async`) and done by the
short-lived task `netclose`.

lwIP runs the caller's socket call in the caller's task under its core lock. The TCP/IP task `tcpip` handles
input and timers.

```mermaid
sequenceDiagram
    participant H as vnet_isr
    participant V as vnet task
    participant T as tcpip task
    participant A as App task

    A->>A: recv: net_recvfrom, lwip_select with timeout
    H->>V: sem_post
    V->>T: netdev_rx, netif input posts the packet
    T->>T: IP and TCP, data into the socket's mailbox
    T-->>A: wake the select, poll_notify
    A->>A: lwip_recvfrom, copy_to_user
```

Sending goes the other way: lwIP calls `link_output` (`net/netdev.c`), which calls the driver's `send`
(`vnet_send`). The driver interface is in [netif.md](../drivers/netif.md).

`net/sys_arch.c` maps lwIP's semaphores, mailboxes, mutex and threads onto kernel objects. Its core lock holds
off a kill until the unlock.
