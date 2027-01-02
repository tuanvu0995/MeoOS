# SSH server as an installable package (**Planned**)

Decision of the owner (2026-12-24): the SSH server is off unless the user wants it, and it is an installable
package, not part of the base system. What people usually need, the SSH client, stays in the system
([ssh.md](ssh.md#client)). The SDK's agent is separate from the server and does not need it.

Nothing in sections 2 to 8 is built. Section 1 says what exists today, section 9 what has been tested and
what is left. This plan depends on three branches that are not merged: `processes`
(programs as processes, `docs/kernel/syscall-design.md`), `packages` (`docs/packages/packages.md`) and `services`
(`docs/system/services-design.md`); it was written against their documents as of 2026-12-24 and has to be read again
when they merge.

## 1. Today

* `sshd` is kernel code: `net/sshd.c`, `net/sshd_auth.c`, `net/scp.c`, linked into every image. It is a
  command (`net_service_cmds`) that init starts from `/etc/inittab` (`sshd:respawn:sshd`, written to a fresh
  disk by `kernel/users.c`) and restarts when it ends. There is no way to switch it off except editing
  `/etc/inittab`, and no build without it.
* `scp`'s server side writes the file in pieces of 64 KB. With 1 KB pieces an upload to a PC that runs from a
  USB stick reached 0.5 MB/s: a file system write of 1 KB costs about as much as one of 64 KB.
* It listens on all interfaces, port 22 (`Port` in `/etc/ssh/sshd_config`), creates its host key at the first
  start, and refuses accounts without a password, so on a fresh disk (root without a password, no keys)
  it listens but nobody can log in.
* The protocol is in the SSH library `lib/ssh/` ([ssh-client-design.md](ssh-client-design.md)); the server
  uses its wire and transport layers and still has its own login loop, channel and lockout code.
* Build option today: **`make SSHD=0`** leaves the server (and `scp`'s server side) out of the image and out
  of a fresh disk's `/etc/inittab`; the default `SSHD=1` is the development image that the SDK and the tests
  need. Tested (section 9). The client and the library are in both. For C code the option
  is one macro: `CONFIG_NO_SSHD` is defined (without a value) when `SSHD=0` and not defined otherwise
  (`Makefile`, right after `SRCS`). **Once `services` is merged**, sshd is no longer an inittab line but an
  entry of the built-in service table in `kernel/init.c`: `SSHD=0` must then drop that entry
  (`#ifndef CONFIG_NO_SSHD` around it), and the inittab handling in `kernel/users.c` goes away.

## 2. Target

```
                 ssh client (in the system)      sshd package (optional)      SDK agent (its own package)
                          \                               |                          /
                           +---------- SSH library: lib/ssh/, sdk/include/ssh.h -------+
                                       Monocypher, SHA-256, five port functions
```

| | Release image | Development image |
|---|---|---|
| SSH library, `ssh`, `ssh-keygen` | in the system | in the system |
| `sshd` | not installed; available as a package | present (kernel `sshd` today, the package later), started for the tests and the SDK |
| After installing the package | off; nothing listens until the user turns it on | |

The server package depends on the library and on nothing of the agent; the agent depends on the library and
on nothing of the server. A machine can have either, both or neither.

## 3. What moves out of the kernel image

| Today | Becomes |
|---|---|
| `net/sshd.c`, `net/sshd_auth.c` | the program `sshd` in the package, a process. Its session code changes from "a kernel task running `shell_run` on a `struct tty`" to "a pty and a shell process" |
| `net/scp.c` (run by sshd for `exec scp ...`) | a program `scp` in the same package, started by sshd like any command |
| `/etc/ssh/sshd_config`, `/etc/ssh/ssh_host_ed25519_key` | stay where they are (administrator's files, not package files), created by the package at first start |
| the `sshd` line in `/etc/inittab` | a service definition in the package (section 4) |
| `lib/ssh/`, `net/ssh_port.c`, the SSH client (a Rust program) | stay. The library is built a second time for processes as `$(BUILD)/user/libssh.a` (`user/libssh.mk`, port functions in `user/ssh/ssh_port.c`), which the client already uses |

Expected saving in the kernel image: the three files above (about 1500 lines). Not measured.

**Prerequisites from the process layer.** sshd cannot be packaged before all of them exist. The process work
has taken the three that were missing (state as of 2026-12-24, from its plan, none merged):

| Need | How it comes | State |
|---|---|---|
| Network sockets as descriptors of a process, `accept` on a socket handed over at start, the peer's address | the socket system calls (`net/net_syscalls.c`, network branch) | written, waits for the merge with `processes` |
| Never block in one connection (one sshd serves several) | first `O_NONBLOCK` (`fcntl` `F_SETFL`, mapped to `FIONBIO`; `SOCK_NONBLOCK` at `socket` and `accept`), so a receive returns `EAGAIN`; `c3_sock_nonblock()` in `sdk/include/netapi.h` wraps it. The library itself needs only its non-waiting `ssh_port_recv`, which the userspace port does with `MSG_DONTWAIT` (`user/ssh/ssh_port.c`). Later `ppoll`, so that sshd sleeps instead of polling every 5 ms | `O_NONBLOCK`: in the process work's current rebase. `ppoll`: planned; **the socket layer (`net/net_syscalls.c`, `net/sock_inet.c`) then has to implement the `poll` operation of `struct fdops` and call `poll_notify` where data arrives or the peer closes. Planned on the network side, not written: the interface does not exist yet** |
| Start the session's shell as the user who logged in | a **spawn call** with a start structure (arguments, descriptors for 0/1/2 such as the pty slave, environment, working directory, uid, gid) that returns the pid at once and reports the exit; a uid other than the caller's needs root. **sshd does not `fork`**: it is one process with one connection table, not a process per connection | planned by the process work |
| A terminal for the session | the pty of the process work's terminal chain, its slave end given to the spawned shell | in the rebase |
| Check a password | a thin system call over `user_check_password()` that answers only yes or no and delays after failures in the kernel. Who may call it is open (sandbox work) | planned |
| Random numbers, root-owned files with modes | `getrandom`, the file calls | exist |

**Does sshd want `setuid`/`setgid` for itself?** Not for sessions: the spawn call sets the user. It would be
useful for one thing later: a worker without rights that parses everything a peer sends before login, as
OpenSSH's privilege separation does. Without `fork` that worker would be a second program started by the
spawn call with an unprivileged uid, so the spawn call covers that too. **sshd does not need `setuid`.**

**Permissions the package needs** (to be named by the sandbox work; listed in the package's manifest):

| Permission | For |
|---|---|
| network, listen | accepting connections on the socket the manager hands over |
| check password | password logins (not needed when `PasswordAuthentication no`) |
| spawn as user | the session's shell with the uid and gid of the account |
| pty | a terminal for the session |

## 4. Service definition, start and stop

The package (agreed design of the packages work, not code): a signed set of files installed under
`/data/apps/<id>/`, here the programs `sshd` and `scp`. Both are C: an ELF64 `ET_EXEC` linked with
`sdk/user/app.ld` that carries the "c3os" note is accepted, whatever language it was written in. `app.elf` is
optional for a package that has a service or a command. In its `package.conf`:

```
id                   = meo-sshd
service.sshd.exec    = sshd
service.sshd.listen  = tcp:22
service.sshd.user    = root
command.scp.exec     = scp
```

* `service.NAME.user` is mandatory; root has to be written out. At most two services per package.
* `command.NAME.exec` makes `scp` a shell command (sshd starts it for `exec scp ...`); refused when the name
  collides with a system command.
* **Only the signature makes a system package.** The installer verifies it against a vendor-class key and
  records that in the root-owned `pkg.info` (`pkg_signer_is_vendor(id)`); nothing in `package.conf` can claim
  it. `service.*` and `command.*` entries and the id prefix `meo-` are refused for every other signer, and an
  upgrade cannot change the signer class. Only test keys exist so far.
* The program's manifest declares the sandbox permissions of section 3, among them the right to accept
  connections (`SBX_NET_LISTEN`, checked as `PERM_NET_LISTEN` on the listening system calls:
  [network.md, Incoming connections](network.md#incoming-connections)); a package needs the user's yes for it on top of the signature.

* **Off after install**, always (`enabled = no`). Turning it on is the user's act: `service enable sshd` and
  `service start sshd`, later a switch in Settings. `service disable sshd` and `service stop sshd` end it; the
  state persists in `/etc/services.off`.
* **Started on the first connection** (`listen`): the manager in init owns the socket and hands it to sshd at
  start (descriptor 3 for a process). Port and address come from the service definition: `tcp:<port>` or
  `tcp:<address>:<port>`. `Port` in `sshd_config` then no longer applies and is reported as ignored.
* **One instance serves all connections** on the handed-over socket. sshd decides itself when to exit: when
  no session and no connection that has not logged in is open (`idle_exit` in the definition is only a hint,
  passed in the environment); the manager then takes the socket back. Connections that arrive meanwhile stay
  in the listen queue.
* **Logs**: what sshd prints (logins, failed logins with the peer's address, lockouts) goes to standard error
  and lands in `/var/log/services/sshd.log` (64 KB, one rotated file). Passwords and keys are never logged.
* **The firewall check** (`net_allowed`) stays in sshd, right after `accept`.

## 5. First run

The rule: **nothing is accepted before somebody can log in, and passwords are off unless the user turns them on.**

Agreed with the services work: the manager has **no first-time step**. `service enable` only flips the
state. sshd does its own first-start work **every time it starts, before it accepts a connection**:

1. `pkg install sshd`: files only. No host key, no socket, service disabled.
1. `service enable sshd` (later the Settings switch), `service start sshd` or the first connection start it.
2. sshd, before accepting:
   * host key: if `/etc/ssh/ssh_host_ed25519_key` is missing, create it (mode 0600, root) from `getrandom`,
     which waits until the generator is seeded, and log its fingerprint (`ssh_key_fingerprint`) so that it can
     be compared at the first connection from another computer. If it exists: the owner and mode checks of
     today. Never replaced automatically;
   * configuration: if `/etc/ssh/sshd_config` is missing, write it with the defaults recommended in
     [ssh-security.md](../security/ssh-security.md): `PasswordAuthentication no`, `PermitRootLogin prohibit-password`;
   * **can anybody log in?** At least one account with a usable `authorized_keys` (safe owner and mode), or,
     with `PasswordAuthentication yes`, one with a password.
3. If the host key check fails or nobody can log in, sshd writes **one clear line to standard error**, for example
   `sshd: no account can log in: add a public key to ~/.ssh/authorized_keys (or set PasswordAuthentication yes and a password)`,
   and **exits with code 78**. For the manager 78 means "configuration problem, do not restart": the service
   is `failed` with the reason `refused to start`, `service status sshd` shows that last log line, and a new
   `service start` or `service enable` tries again. Any other non-zero exit is restarted with backoff.
   This applies once services are processes; the kernel sshd of today keeps its behaviour (it listens, and
   refuses accounts without a password).
4. Removing the package leaves `/etc/ssh/` in place (it identifies the machine to clients).

## 5a. Who runs as root: privilege separation (design, not code)

The part that reads what strangers send must not be root. Target, with the process layer's spawn call:

```
 manager --listening socket--> sshd (root, small)
                                 |  accept, firewall, lockout, limit on connections not logged in
                                 |  spawn, as the account "sshd" (no rights, no home), one per connection:
                                 v
                               sshd-net <== the connection ==> peer
                                 |  everything before login: version, key exchange, packets, login requests,
                                 |  all on lib/ssh. Asks the parent over a pipe pair, three questions only:
                                 |    sign this exchange hash (32 bytes) with the host key   -> 64 bytes
                                 |    may <user> log in with this key / this password       -> yes or no
                                 |    I am done: here is the connection state for <user>    -> (exits)
                                 v
                               sshd (root): spawn, as the user who logged in:
                                 sshd-session  holds the connection and the pty's master end, relays
                                 shell         on the pty's slave end as descriptors 0, 1, 2
```

* **The root parent** holds the host key, the lockout table and the connection limits, asks the kernel's
  password check (the yes/no call) and looks up `authorized_keys`, and starts processes. It never parses a
  packet. What it reads from a worker is three fixed-size message kinds; a worker that sends anything else
  is ended.
* **`sshd-net`**, one per connection that has not logged in, under a dedicated account. A flaw in packet
  parsing gives an attacker a process without rights, without the host key and without a way to start a
  session: the parent starts one only after its own yes to that user in that connection.
* **`sshd-session`**, after login, runs as the user. It gets the connection, the pty's master end and the
  transport state (session keys, sequence numbers) and does the channel work. A flaw after login gives the
  user what the user already has.
* The password of a password login passes through `sshd-net` (it arrives encrypted for it) and is handed to
  the parent for the check; with keys only, no secret of the account ever is in the worker.

What the library needs for this (none of it exists; each is small):

1. **A signing callback** instead of the secret key in the structure: `int (*host_sign)(void *ctx, uint8_t
   sig[64], const uint8_t hash[32])` in `struct ssh_transport`; `host_sk` stays as the simple case for a
   program that holds its own key. Today `host_sk` must be in the process that does the key exchange.
2. **Moving a connection to another process**: `ssh_export(t, buf)` / `ssh_import(t, buf, fd)` for the
   state after login (keys, sequence numbers, counters), allowed only between packets and not during a key
   exchange. The structure has no pointers into itself apart from the current packet, so this is a copy
   with checks. Re-keying after the move needs the signing callback again, so `sshd-session` keeps a pipe
   to the parent for that one question.
3. Nothing for login: `ssh_auth_serve` already takes the decisions as callbacks; in `sshd-net` they ask the
   parent.

What the process layer needs on top of section 3: descriptors beyond 0, 1, 2 in the spawn call's start
structure (the connection, the pipe pair, the pty master), and pipes.

**Order of shipping**, if the full separation is too much for the first packaged version:

1. *First packaged version:* one root process, keys only by default, sessions spawned as the user. Root
   parses packets, as the kernel sshd does today (which is worse: it parses them in the kernel). This is
   already a step up from today, and the only version possible before pipes and extra descriptors exist.
2. *Then* the signing callback and `sshd-net` for everything before login: this covers the packets
   anybody on the network can send, which is where the exposure is.
3. *Then* `sshd-session` as the user (state export), which removes root from the packets of logged-in users.

## 6. Until then: the kernel sshd

Agreed with the services work:

* The kernel `sshd` stays for now, built into development images only (`SSHD=1`, the default while every image
  is a development image).
* Its default changes from "started at boot" to "disabled" only at the services work's on-demand stage,
  announced beforehand. In the same merge `tools/ssh-test.py` and the SSH steps of `tools/net-test.py` enable it
  over the serial console (`service enable sshd`, `service start sshd`) before they connect.
* As a kernel-task service it takes its listening socket from the manager (`service_listen_fd()`), or creates
  one when started by hand.

## 7. What the SDK agent needs from this work

From the server package: nothing. From the library ([ssh-client-design.md](ssh-client-design.md), section 3):
the server role with callbacks, key-only login with its own key list, the `meo-dev` subsystem, several channels
with flow control, fingerprints for pairing, the lockout table. All of it is in the library and passes the
host tests; none of it has run on the OS. The agent is a second service of the same `listen` form on its own
port. It is a Rust program that links the C library, so the library has to be available as a static library
with a C header for packages, built once for the kernel image and once for userspace from the same sources.

## 8. Open questions

For the **services** work (the first two are answered, see section 5):
1. ~~A first-start step in the manager?~~ No: `service enable` only flips the state; sshd does the work itself.
2. ~~How does a service say "fix this first"?~~ Exit code 78.
3. With `listen = tcp:<address>:<port>`: can a second definition of the same package listen elsewhere (for
   example loopback only, for the SDK inside a virtual machine)?

For the **packages** work: answered, see section 4 (two programs and a service in one package: yes, with
`command.NAME.exec` for `scp`; system package: by signature only; C: allowed).

For the **SDK** work:
7. `devd` links the library from Rust: who owns the Rust binding (a thin `extern "C"` module next to `devd`),
   and is the library built by `user/user.mk` or by cargo's build script?
8. Lockout and the cap on connections that have not logged in are per listener; with sshd and the agent on one
   machine an address locked out by one is not locked out by the other. Intended?

For the **owner**:
9. Re-keying in the server: the library has it and it passes the host tests; switching it on in the kernel sshd
   is one line plus a QEMU run. Without it, OpenSSH clients are disconnected after about 1 GB in one connection.
10. Post-quantum key exchange (`mlkem768x25519-sha256`): current OpenSSH warns when it is missing. It needs
    ML-KEM, which is not in the tree. Not planned; say if it should be.
11. File copy from the OS (`scp`/`sftp` client): left out. The old scp protocol would be small on top of
    `net/scp.c`, but current OpenSSH clients no longer speak it by default and servers keep it only for
    compatibility; sftp is a protocol of its own. Wanted?

## 9. Tested, and left to do

Built and run in QEMU on ARM64 (`main` e9bdff3 plus this work): `tools/ssh-test.py` 97 of 97 (server and
client), `tools/net-test.py` 22 of 22, `tools/ssh-term-test.py` (a session from the Terminal app),
`tools/ssh-host/run.py` 70 of 70 on the development computer. The image built with `SSHD=0` boots without an `sshd` command, without the `sshd` line in a fresh
`/etc/inittab` and with nothing answering on port 22, while `ssh` and `ssh-keygen` work.

Left to do, in this order:

1. The server's own copies onto the library, as separate changes each followed by `tools/ssh-test.py`: its
   login loop onto `ssh_auth_serve`, its channel onto `ssh_conn_*`, its lockout onto `ssh_lockout_*`.
2. When `services` is merged: sshd as an entry of the built-in service table, `SSHD=0` dropping that entry
   (section 1), the tests enabling it first (section 6).
3. The packaged server, when the prerequisites of section 3 exist.

Not planned here: amd64 (paused).
