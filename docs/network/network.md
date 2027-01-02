# Networking and random numbers

What the ARM64 QEMU target has: an Ethernet interface (virtio-net), the lwIP TCP/IP stack with DHCP, DNS,
ICMP, TCP and UDP, the services built on it (`sshd`, `httpd`, time sync), and a kernel random number generator
seeded from real entropy. Drivers plug in through one small interface, described in [netif.md](../drivers/netif.md).

## Running

    make BUILD=build-arm64 qemu

starts QEMU with user-mode networking and an entropy device. The full command line (`make -n qemu` prints it):

    qemu-system-aarch64 -M virt,gic-version=2,highmem-ecam=off -accel tcg -cpu cortex-a57 -smp 2 -m 128M \
        -kernel build-arm64/c3os.elf \
        -device ramfb -device virtio-keyboard-device -device virtio-tablet-device \
        -global virtio-mmio.force-legacy=false \
        -drive file=build-arm64/disk.img,if=none,format=raw,id=hd0 -device virtio-blk-device,drive=hd0 \
        -netdev user,id=n0,hostfwd=tcp:127.0.0.1:2222-:22,hostfwd=tcp:127.0.0.1:8080-:80 \
        -device virtio-net-device,netdev=n0 \
        -device virtio-rng-device -serial mon:stdio

| Make variable | Default | Meaning |
|---|---|---|
| `SSH_PORT` | 2222 | port on this computer (127.0.0.1 only) that reaches the guest's ssh server |
| `HTTP_PORT` | 8080 | the same for the guest's web server |
| `QEMU_NET` | the `-netdev`/`-device` pair above | set it empty for a machine without network |
| `QEMU_RNG` | `-device virtio-rng-device` | set it empty to see what happens without entropy |

Inside the guest the address is 10.0.2.15, the gateway (this computer) 10.0.2.2 and the DNS server 10.0.2.3.
From this computer: `ssh -p 2222 root@127.0.0.1` (set a password with `passwd` first) and `curl http://127.0.0.1:8080/`.

## What works

| | |
|---|---|
| Link | virtio-net (modern virtio-mmio), receive by interrupt, link up/down follows the device (`set_link` in the QEMU monitor) |
| Address | DHCP; the lease is dropped when the link goes down and requested again when it returns. It is used as soon as it is acknowledged ([netif.md](../drivers/netif.md#address-conflicts)) |
| DNS | lwIP resolver with the servers from DHCP; `/etc/resolv.conf` is kept in step for programs that resolve by themselves |
| Protocols | ARP, IPv4, ICMP echo, UDP, TCP |
| Services | `sshd` (22, off until `service enable sshd`; started by the first connection), `httpd` (80, off until `service enable httpd`; started by the first request), `timesync` (sets the clock from `/etc/ntp.conf`, a few seconds after the lease) |
| Commands | `ifconfig`, `ping`, `nslookup`, `wget`, `rng`, `nettest` |
| Firewall | rules and a per-source connection limit for `sshd` and `httpd` (`net/firewall.c`, [security.md](../security/security.md)) |
| System Settings | the Network pane lists every interface: state, address, mask, router, DNS, MAC, driver, counters |
| Firewall | on by default: from outside only answers, ping, enabled services (local network) and what a rule allows ([firewall.md](firewall.md)) |
| Several interfaces | up to 4; the default route goes to the usable one with the lowest metric ([netif.md](../drivers/netif.md)) |

Outgoing HTTPS is a library for programs ([https.md](https.md)), used by `wget`.

Not there: IPv6, `select`, TLS for servers, Wi-Fi, static address configuration from the UI (the kernel call
`netdev_set_ipv4()` exists). The clock is set at boot from the hardware clock where the machine has one
([time.md](../system/time.md)); without one the time is unknown until `timesync` has an answer. The stack is
limited to 16 sockets (`net/lwipopts.h`); its buffers are described under
[Buffers and memory](#buffers-and-memory). The limits of the socket system calls are listed under
[Known gaps](#known-gaps).

## Buffers and memory

A connection moves at most one window of data per round trip, so the window decides the speed on any path that
is not very short.

| What | Size |
|---|---|
| TCP receive window and send buffer, per connection | 45 segments (64 KB) at first, growing to 720 (1 MB, about 70 MB/s at a 15 ms round trip) with window scaling (RFC 7323). A peer that does not offer scaling is held to a 64 KB window |
| queues between drivers, the TCP/IP task and sockets | 1024 entries to the TCP/IP task, 768 per connection (8 and 6 KB of pointers) |
| all memory of the stack together (`net/netmem.c`) | at most 1/64 of the kernel heap, at least 4 MB, at most 32 MB |

**Growth.** When a program reads a whole window, or the peer acknowledges a whole send buffer, within 300 ms,
that window or buffer doubles: it may have been what limited the rate. A slow path or a slow reader stays at
64 KB. Nothing grows while the stack is short of memory, and a buffer does not shrink again while the
connection lasts. Round trips of 300 ms or more do not grow. An SSH upload is also limited by the 256 KB channel window of the session ([ssh.md](ssh.md)).

Nothing is reserved: memory is taken for frames and data that are queued, and given back. When more than half of
the limit is in use, `send` on a socket waits (or returns `EWOULDBLOCK`), so that acknowledgements, which free
memory, still find room. At the limit an allocation fails: a frame is dropped and TCP repeats it later.

`tools/tcp-window-test.py` checks the scaled window between two guests; `tools/e1000e-test.py --delay 15` prints
transfer rates with a round trip that QEMU alone does not have.

## For programs

Three levels, from the one apps should use to the one a ported C library uses:

| Level | Where | For |
|---|---|---|
| `meokit::net` (Rust) | `sdk/rust/meokit/src/net.rs` | Rust apps |
| `c3_socket()`, `c3_connect()`, ... (C) | `sdk/include/netapi.h` | C apps, and what `meokit::net` is built on |
| Linux socket system calls | `net/net_syscalls.c` | a C library ported from Linux; `sdk/user/lib/net.c` |

Kernel code (services, shell commands) uses `net_socket`, `net_connect`, `net_send`, `net_recv`, `net_close`, ...
(`net/netsock.h`; see [Ending a task that is using the network](#ending-a-task-that-is-using-the-network)), lwIP's
own `lwip_*` calls for what never waits (`lwip_bind`, `lwip_listen`, socket options), and
`net_resolve(host, &ipv4)` from `net/net.h`.

Nothing closes the sockets that a kernel task opened with `net_socket` when the task is killed. A service that
listens on a port therefore keeps a static `struct net_listener` (`net/net.h`): `net_listener_reclaim()` before
it creates its socket closes the socket that a dead earlier run left behind, and `net_listener_keep()` records
the new one. `sshd` and `httpd` do this; without it `service restart httpd` ended with `cannot listen on port
80`. Sockets of connections that were open when a service was killed are still not closed.

### Rust

```rust
use meokit::net::{self, TcpStream};

let s = TcpStream::connect("example.com", 80)?;      // resolves the name, then connects
s.set_timeout(5000);                                  // ms, for read and write
s.write_all(b"HEAD / HTTP/1.0\r\nHost: example.com\r\n\r\n")?;
let mut buf = [0u8; 512];
let n = s.read(&mut buf)?;                            // 0 = the other side closed
```

also `net::resolve(host) -> Option<[u8; 4]>`, `net::UdpSocket` (`bind`, `send_to`, `recv_from`) and
`net::interfaces()`. `rust/c3apps/src/apps/nettest.rs` exercises all of it (`nettest example.com`).

### Is there a network? `net_online()`, `net_status_flags()`

For status displays (the top bar) and anything that only needs to know whether
the machine is connected: `sdk/include/netinfo.h` has `uint32_t net_status_flags(void)` and
`bool net_online(void)`; in Rust `net::status_flags()` and `net::online()`.

The network layer keeps one word current (`net/netdev.c`, `refresh_status()`), rewritten whenever an
interface is registered or removed, its carrier changes, or it gets or loses its address (DHCP bound or lost,
static address set). Reading it is a single memory read: **no lock, no waiting, any context**, also with
another lock held or from an interrupt handler. `net_info()` takes the TCP/IP stack's lock and must not be
called with another lock held or once a frame; use it for addresses, names and counters, when the user opens
a page that shows them.

| Bit | Meaning |
|---|---|
| `NET_ST_PRESENT` 1 | at least one interface is registered |
| `NET_ST_LINK` 2 | at least one has a carrier |
| `NET_ST_ONLINE` 4 | at least one is up, has a carrier and an IPv4 address (`net_online()`) |
| `NET_ST_ETHERNET` 8, `NET_ST_WIFI` 16 | an interface of that type is online |
| `NET_ST_DHCP` 32 | the interface with the default route has its address from DHCP |
| `NET_ST_TYPE(flags)` (bits 8 to 15) | `enum net_type` of the interface with the default route when online, otherwise of the first registered one |

`ifconfig` prints the word as its last line (`status: online (ethernet, dhcp)`, `status: no link`,
`status: no address`), and `tools/net-test.py` checks that it follows the cable: carrier off, carrier on, a new
lease.

Limits: the value may be a moment old; "online" says nothing about whether the Internet answers; there is no
notification when it changes (poll it, it costs nothing); a Wi-Fi driver's signal strength is not in it.
Apps that run as processes cannot call it: there is no system call for it (they read `net_info()`).
**Planned:** a place on the shared read-only page or a system call.

### The network API for apps: `sdk/include/netapi.h`

A small C interface, IPv4 only: `c3_socket`, `c3_connect`, `c3_bind`, `c3_listen`, `c3_accept`, `c3_send`,
`c3_recv`, `c3_sendto`, `c3_recvfrom`, `c3_sock_timeout`, `c3_sock_nonblock`, `c3_shutdown`, `c3_sock_close`,
`c3_resolve`, and `net_info()` from `sdk/include/netinfo.h`. Every function returns 0 or a count, or a negative
Linux errno. Addresses are in network byte order, ports in host order.

The header has two implementations with the same behaviour, so app code does not care how it is run:

| App is | Implementation | Built on |
|---|---|---|
| a kernel task | `net/netapi.c` | lwIP's socket calls |
| a process of its own | `sdk/user/lib/net.c` (part of `libc3.a`) | the socket system calls below |

`meokit::net` calls only this header, which is why the same Rust source works in both worlds.

### Socket system calls

These calls serve apps that run as processes ([syscall-design.md](../kernel/syscall-design.md)). They are built where the
architecture has user processes (ARM64; `PROC_SRCS` in the Makefile). Numbers, argument order, structure
layouts, flags, option numbers and error numbers are Linux's (AArch64 table), so a C library written for
Linux works without changes.

| Number | Call | Notes |
|---|---|---|
| 198 | `socket(family, type, protocol)` | `SOCK_NONBLOCK` is honoured; `SOCK_CLOEXEC` is kept as the descriptor flag |
| 199 | `socketpair(family, type, protocol, fd[2])` | the family's `pair` operation; only `AF_UNIX` has one |
| 200 | `bind` | |
| 201 | `listen` | |
| 202 | `accept` | |
| 242 | `accept4` | `SOCK_NONBLOCK`, `SOCK_CLOEXEC`; any other flag: `-EINVAL` |
| 203 | `connect` | |
| 204, 205 | `getsockname`, `getpeername` | |
| 206, 207 | `sendto`, `recvfrom` | `send`/`recv` are these with a null address; `MSG_PEEK`, `MSG_DONTWAIT`, `MSG_WAITALL`, `MSG_NOSIGNAL` |
| 208, 209 | `setsockopt`, `getsockopt` | for `AF_INET`: `SO_REUSEADDR`, `SO_TYPE`, `SO_ERROR`, `SO_BROADCAST`, `SO_RCVBUF`, `SO_KEEPALIVE`, `SO_RCVTIMEO`, `SO_SNDTIMEO`, `TCP_NODELAY`, `IP_TOS`, `IP_TTL`; `IP_RECVERR` is taken and does nothing (lwIP passes no ICMP errors on; glibc's resolver sets it); unknown: `-ENOPROTOOPT` |
| 210 | `shutdown` | |
| 0x1070 | `net_info(index, struct net_info *out)` | MeoOS call: interface status (`sdk/include/netinfo.h`); `-ENODEV` past the last one |
| 0x1071 | `net_resolve(const char *host, uint32_t *ipv4)` | MeoOS call: the kernel's resolver; 0 or `-ENOENT` |

All of them need the network permission (`PERM_NETWORK`, `include/perm.h`): a sandboxed app without it gets
`-EACCES` from every call in the table, except on a socket of a family that stays on the machine (`.local`:
`AF_UNIX`, [syscall-design.md](../kernel/syscall-design.md#local-sockets-socketpair-sendmsg-recvmsg)). For the socket calls
the check is made by family in the handler (`allowed()` in `net/net_syscalls.c`), not at registration; a process
whose rights mask has no network is refused there without a question ([helpers.md](../packages/helpers.md)). Calls that open the process to
others need [a second permission](#incoming-connections). A socket is an
ordinary file descriptor: `read`, `write`, `close` and `ioctl` (`FIONBIO`, `FIONREAD`) work on it, and it is
closed when the process ends.

Neighbours that live elsewhere:

* `getrandom` (278) is registered in `proc/syscall.c`, not here. It needs no permission.
* `sendmsg` and `recvmsg` (211, 212) are in `proc/sockmsg.c`.

### Address families

`net/net_syscalls.c` is the generic half: it owns the file descriptor, the permission class, the argument
checks and all copying to and from the process. What a socket does is decided by its address family through
`struct sock_family` (`include/sockfam.h`), a table of operations (`create`, `bind`, `connect`, `send`,
`recv`, ...). Families register themselves; the linker collects the pointers in the `sockfam` section
(kept by `KEEP(*(sockfam))` in the linker script, `soc/<soc>/link.ld`).

| Family | Number | File | Status |
|---|---|---|---|
| `AF_UNIX` | 1 | `proc/unix.c` | pairs, and names in the file system (`bind`, `connect`); stream, seqpacket, datagram |
| `AF_INET` | 2 | `net/sock_inet.c` | TCP, UDP and raw sockets on lwIP |
| any other | | | `socket()` returns `-EAFNOSUPPORT` |

To add a family:

1. Write one file with the operations it has. An operation a family does not have stays `NULL`; the call
   then returns `-EOPNOTSUPP`. The conventions (kernel copies of addresses in Linux layout, Linux flags and
   option numbers passed through untranslated, negative errno results) are at the top of `include/sockfam.h`.
2. End the file with

   ```c
   static const struct sock_family my_family = { .family = 16, .create = my_create, /* ... */ };
   SOCK_FAMILY(my_family);
   ```

3. Nothing else: no edit in `net_syscalls.c`, no list to extend. A new machine's linker script needs the
   `sockfam` lines next to its other tables (copy them from `soc/qemu-virt/link.ld`).

### Known gaps

| Gap | Effect |
|---|---|
| IPv4 only | `socket(AF_INET6, ...)` returns `-EAFNOSUPPORT`; `getaddrinfo`-style code must fall back to IPv4 |
| no `select` (`ppoll` and `epoll` are there) | non-blocking sockets with `ppoll` or `epoll`; a socket from `accept` is blocking unless `accept4` or `fcntl` says otherwise |
| 16 sockets in the whole system | `MEMP_NUM_NETCONN` in `net/lwipopts.h`, shared by the kernel services and all processes |

### How long `connect` waits

| Case | Result |
|---|---|
| the peer does not answer | the SYN is sent again every 3 s, 12 times (the most lwIP allows), then `-ETIMEDOUT` (`TCP_SYNMAXRTX`, `net/lwipopts.h`): about 36 s. Up to about a minute for an address on the local network that does not answer ARP, because no SYN is sent again while the last one waits there |
| the caller set `SO_SNDTIMEO` (`c3_sock_timeout`, `TcpStream::connect_within`) | `-EINPROGRESS` after that time, as on Linux; closing the socket ends the attempt |
| non-blocking socket | `-EINPROGRESS` at once; `ppoll` for `POLLOUT`, then `SO_ERROR` |
| Ctrl-C, a signal, the task is ended | `-EINTR` within 500 ms |

The cost of the long default: an attempt on a dead address holds a socket (of 10) and a TCP control block (of 8)
for up to about a minute. A program that must not wait that long sets its own limit.

### Incoming connections

Reaching out and being reached are two permissions. `PERM_NETWORK` is enough for a client. Whatever lets others
reach a process unasked needs `PERM_NET_LISTEN` (the sandbox's `net-listen`) as well. An installed app holds it only
if its manifest declares it and the user said yes; without a window nobody is asked, and it gets `-EACCES`.

What can then reach the socket depends on who signed the app, and holds with the firewall on or off
([firewall.md](firewall.md#ports-of-apps)): a third-party app is reached from the local network only, and cannot
open a raw socket. A third-party app is never asked the general question: it listens only on a port the user
opened for it with `allow_inbound`, which asks about that port.

A refusal that is already certain comes before any question: `listen`, `accept` and a datagram `bind` to a chosen
port fail with `-EACCES` without asking about the network first (`cannot_listen`) when the app does not declare
`net-listen`, the user has refused it, or it is a third-party app that has no yes to it yet. A third-party
app's raw socket is refused the same way, whatever it holds. Only a socket that such an app made itself has been
through the network question already, at `socket`, where the kernel cannot know yet that a server is meant.

| Call | Needs `PERM_NET_LISTEN` | Why |
|---|---|---|
| `listen` (201), `accept`, `accept4` | always | a server. `accept` is checked too, for a listening socket the process did not open itself |
| `bind` (200) | a datagram socket and a chosen port | it receives from anybody who knows the port. The family says so (`sock_family.bind_listens`) |
| `socket` (198) | `SOCK_RAW` | a raw socket is given every packet of its protocol that reaches the machine, for any port |
| `bind` to port 0, stream `bind`, `connect`, `sendto`, `recvfrom`, the rest | never | what a client does. A stream socket is unreachable until `listen` |

```mermaid
flowchart LR
    c["socket call"] --> l{"local family?"}
    l -- yes --> ok["no permission"]
    l -- no --> n{"PERM_NETWORK"}
    n -- denied --> no["EACCES"]
    n -- granted --> s{"listen, accept, raw socket,<br/>datagram bind to a port?"}
    s -- no --> go["family does the work"]
    s -- yes --> p{"PERM_NET_LISTEN"}
    p -- denied --> no
    p -- granted --> go
```

The checks are in `net/net_syscalls.c` (`allowed`, `may_listen`), not in the `SYSCALL()` registrations, because
they depend on the family and the arguments; `AF_UNIX` is never affected. The kernel's own services (sshd, httpd)
are kernel tasks and make no system calls.

A UDP client still receives datagrams from anybody who finds out the port the system picked for it. It cannot
choose that port.

`ppoll` works on sockets: the address family has a `poll` operation, and `net/netsock.c` wraps the netconn's
event callback to call `poll_notify`.


## Ending a task that is using the network

lwIP is written for callers that always come back. In this system a task can be ended at any moment
(`task_kill`: Ctrl-C on an app, the Task Manager, a process that is killed), and one that was ended inside
the stack used to leave damage behind. What is done about it, all of it built and tested
(`tools/net-test.py`: 24 tasks ended while waiting in `recv` and in `connect`, then a new connection and an
ssh login still work):

| Where the task was | What went wrong | Now |
|---|---|---|
| inside an lwIP call, holding the core lock | the lock stayed taken for ever: the TCP/IP task and every socket user waited | the lock is taken inside a no-kill section (`net/sys_arch.c`, `sys_mutex_lock`): the kill is carried out at the unlock. lwIP holds the lock only for steps that do not wait |
| waiting in a blocking `connect`, `send`, `close`, `shutdown`, or a DNS lookup | lwIP kept a pointer to a message on the dead task's stack and wrote to it later | `net/netsock.c`: the call runs in a no-kill section and never waits inside lwIP for more than 500 ms; a blocking `connect` is a non-blocking one plus a wait; a lookup holds a kill off until it has its answer (a few seconds at most) |
| inside `select` | an entry on its stack stayed in lwIP's list of waiters | same: `select` is only used inside those calls |
| just after taking a packet or a connection out of a mailbox | it was lost (there are 12 packet buffers) | same; and a mailbox's queue is its own truth (`net/sys_arch.c`), so a kill between a wake-up and the step cannot desynchronise it |
| anywhere, holding a socket | the socket was never closed (there are 10) | an app's sockets (`c3_socket`, `c3_accept`) are closed when its task is collected (`net_close_owner`); a process's by its descriptor table. The owner, or the descriptor, is recorded inside the same no-kill section as the call that made the socket |
| (the collector of dead tasks itself) | closing a socket can wait up to 20 s inside lwIP, and everything that ends is cleaned up by that one task | it never closes a socket itself: `net_close_async()` only notes the socket's number, and `net_close_retry()` (called right after a process's `close()` or `dup3()`, by the reaper task after it has collected dead tasks and once a second, and when a socket is wanted and none is free) starts a short-lived task `netclose` that closes it in the normal way, so what a program wrote before it ended still goes out. `close()` of a process's descriptor goes the same way and returns at once |

The rule for code in `net/`: use `net_socket`, `net_connect`, `net_accept`, `net_recv`, `net_recvfrom`,
`net_send`, `net_sendto`, `net_shutdown`, `net_close` (`net/netsock.h`), never the `lwip_*` call of the same
name. They behave like lwIP's, except that a caller with a kill or a signal pending gets `EINTR` from a call
that would wait (the task then ends when the call returns; for a process the system call never returns to it).
Several tasks may accept on one socket: looking for a connection and taking it are one step under a lock. The
calls that never wait (`bind`, `listen`, the socket options) need no wrapper.

Cost: a task that waits in one of these calls wakes up twice a second to look for a pending kill, and a kill
takes effect after half a second at the latest (20 s in the worst case of a `close` that lwIP cannot finish).
A mailbox waiter looks at its queue again once a second.

`errno` of the socket calls is one per task (`net/arch/cc.h`), not one for the system.

`tools/net-race-test.py` checks how connections end when programs do: writers that share one ssh terminal, a
process that exits without closing, two tasks that accept on one socket (the command `sockrace`,
`net/net_test.c`), and `close()` and exit while another task never lets the system idle. It builds its own
image with `make TESTS=1`.

## Random numbers

`lib/random.c` is the only source of random numbers for keys, salts, nonces and protocol numbers.

* **Generator.** ChaCha20 with fast key erasure: each request produces key stream, the first 32 bytes replace
  the key, the rest is the output. Learning the state later does not reveal earlier output.
* **Entropy.** `platform_entropy()` (HAL) returns bytes from real sources only: on QEMU virt the virtio-rng
  device (`drivers/vrng.c`) and the CPU's RNDR instruction (`arch_entropy()`, present with `-cpu max`); where
  both exist they are XORed. Timer jitter is mixed into every reseed but never counted as entropy.
  The key is re-derived (SHA-256 of old key and fresh entropy) after 1 MiB of output or five minutes.
* **Fail closed.** No output before 32 bytes of hardware entropy have been absorbed:

  | Call | Before the generator is seeded |
  |---|---|
  | `random_get(buf, n)` | returns -1 at once |
  | `getrandom(buf, n, GRND_NONBLOCK)`, Rust `random::fill(&mut buf)` | return -1 / `false` at once |
  | `random_bytes(buf, n)`, `getrandom(buf, n, 0)` | wait (a line on the console says so) |
  | reading `/dev/random` | I/O error |
  | `passwd`, `sshd` | `passwd` fails; `sshd` waits before it creates its host key |

  The one exception is `net_rand()`, used by the TCP/IP stack for DHCP ids, source ports and TCP sequence
  numbers: the stack cannot wait, so without entropy it warns on the console and uses a weak generator.
  Nothing secret depends on it.
* **Checking.** `rng` shows the state and the sources; `rng test` draws 64 KiB and checks bit balance, the byte
  histogram (chi-square) and repeated blocks. That catches a broken generator; it does not prove a secure one.

## Tested

`tools/net-test.py [build directory]` boots QEMU without a window on a fresh disk and checks: the DHCP lease,
`/etc/resolv.conf`, `nslookup`, `ping` to the gateway, `rng test`, a TCP request and a UDP round trip from a
Rust program (`nettest`), the socket system calls from a C process (`socktest`), that no process is left
behind, processes and tasks ended while they wait in the network, the link going down and up, and a password
login with OpenSSH through the forwarded port that runs a network program. It builds its own test image.
`--shot file.ppm` adds a screenshot of the Network pane, `--denied` the refusals without the network permission.
It needs Internet access.

By hand (QEMU 11, fresh disk): `ping` to an Internet address; `wget` of a 3 MB file from a server on the
host with matching SHA-256, and the same file fetched back from the guest's `httpd` through the forwarded
port; NTP (UDP); link down and up from the QEMU monitor (lease dropped and obtained again); seeding from
virtio-rng, from RNDR alone (`-cpu max`, no virtio-rng) and the refusals with neither.
