# SSH client and SSH library: design

Status: **built and tested in QEMU on ARM64** (`main` e9bdff3 plus this work); what was run is in
[section 8](#8-status-and-tests). The user guide is [ssh.md](ssh.md); the server review is
[ssh-security.md](../security/ssh-security.md); the plan for the server as a package is
[ssh-server-package.md](ssh-server-package.md).

## 1. What existed

There was no SSH client: the only outbound programs were `ping`, `nslookup`, `wget` and `ntpd`. The SSH
protocol lived inside the server (`net/sshd.c`, with login policy in `net/sshd_auth.c`), mixed with its
session, shell and terminal code, so nothing else could use it.

## 2. Decisions

* **A library, three users.** The encrypted connection becomes a library, `lib/ssh/` with the one public
  header `sdk/include/ssh.h`. The SSH client, the SSH server and the SDK's agent each sit on top of it and do not
  depend on each other. The library has no reference to the shell, terminals, accounts, the password check or
  files: those reach it through callbacks.
* **One algorithm set, unchanged:** `curve25519-sha256` (also under its `@libssh.org` name), host key
  `ssh-ed25519`, `chacha20-poly1305@openssh.com` (cipher and MAC in one), user keys `ssh-ed25519`, no
  compression. OpenSSH strict KEX is **required** from the peer in both roles. No fallback exists.
  Primitives in the tree: Monocypher (X25519, ChaCha20, Poly1305, Ed25519 with SHA-512) in
  `sdk/third_party/monocypher/`, SHA-256 / HMAC / PBKDF2 in `sdk/lib/sha256.c`, the generator in `lib/random.c`.
  There is no AES, RSA, ECDSA or bcrypt.
* **Languages: the library is C, the client is Rust.** The library is code shared with the kernel's SSH
  server and with other listeners; rule 8 keeps shared code in C, and it must exist once, reviewed once. The
  client is an app, and apps are Rust: `rust/c3apps/src/apps/ssh.rs`, on a thin binding to the library,
  `sdk/rust/meokit/src/ssh.rs`, which is the only place where Rust touches the C structures. (The first version
  of the client was a C file, `net/ssh_client.c`; it was replaced before it was ever built.)
* **Where the client runs.** It is a program of its own, `ssh` (and `ssh-keygen`), a process like the other
  apps (`rust/c3apps/src/bin/`), started by the shell in whatever terminal the shell runs in: the serial
  console or the Terminal app. Everything it needs from the system goes through one trait, `Os` (terminal,
  files with owner and mode, account, sockets, clock, random numbers). There are two implementations:
  `apps/ssh_proc.rs` for a process (the C library for apps) and the host tests' stand-in.
* **File copy is left out.** `scp` towards a current OpenSSH server needs either sftp (a protocol of its own,
  not small) or the old rcp protocol, which OpenSSH has switched off by default on the client side and keeps
  only as a server-side fallback. `ssh host cat file > copy` and `cat file | ssh host 'cat > copy'` work for
  single files, because a command without a terminal is binary-safe in both directions. The server side
  of scp (`net/scp.c`) is unchanged.

## 3. The library

```
lib/ssh/wire.c        packet fields                           moved from sshd.c
lib/ssh/transport.c   version, key exchange, packets, re-key  moved from sshd.c; client role and re-keying are new
lib/ssh/auth.c        RFC 4252, both sides                    server side generalised from sshd.c; client side new
lib/ssh/conn.c        RFC 4254 session channels               new (sshd.c has a single fixed channel)
lib/ssh/keys.c        key, known_hosts, key file text formats base64 and key lines moved from sshd_auth.c; rest new
lib/ssh/lockout.c     per-address lockout table               generalised from sshd_auth.c (one table per listener)
```

The full interface with its comments is `sdk/include/ssh.h`. In short:

| Layer | Functions | Notes |
|---|---|---|
| wire | `ssh_put_u8/u32/string/cstring`, `ssh_get_u8/u32/string`, `ssh_string_is`, `ssh_namelist_has` | bounds-checked; one error flag per buffer |
| transport | `ssh_handshake(t)`, `ssh_send(t, payload, len)`, `ssh_recv(t, wait)`, `ssh_can_send(t)`, `ssh_disconnect(t, reason, text)`, `ssh_wipe(t)` | `struct ssh_transport` holds the socket number, the role and all buffers (6.5 KB) |
| auth, client | `ssh_auth_start`, `ssh_auth_none`, `ssh_auth_password`, `ssh_auth_pubkey` | 1 logged in, 0 refused, -1 lost |
| auth, server | `ssh_auth_serve(t, ops, ctx, cfg, user)` with `struct ssh_auth_ops { pubkey, password, result }` | key lookup and password check are callbacks; `password = NULL` means keys only |
| connection | `ssh_conn_init`, `ssh_conn_poll`, `ssh_conn_alive`, `ssh_chan_open`, `ssh_chan_request`, `ssh_chan_wait_reply`, `ssh_chan_write`, `ssh_chan_consumed`, `ssh_chan_eof`, `ssh_chan_exit_status`, `ssh_chan_close` with `struct ssh_conn_ops { open, request, data, eof, closed }` | 4 channels per connection; whatever is not registered is refused |
| keys | `ssh_key_blob`, `ssh_key_from_blob`, `ssh_key_fingerprint`, `ssh_b64_encode/decode`, `ssh_key_parse_line`, `ssh_key_format_line`, `ssh_key_in_text`, `ssh_privkey_parse`, `ssh_privkey_format`, `ssh_known_hosts_check`, `ssh_known_hosts_line` | work on text in memory; the caller reads the file and checks its owner and mode |
| listener | `ssh_lockout_remaining`, `ssh_lockout_fail`, `ssh_lockout_clear` on a `struct ssh_lockout` | one table per listener |
| port | `ssh_port_send`, `ssh_port_recv`, `ssh_port_ms`, `ssh_port_sleep`, `ssh_port_random` | supplied by the surroundings |

Properties that the server review verified and the library keeps, for every user:

* strict KEX required; during the first key exchange any message other than the expected one ends the
  connection; sequence numbers restart at every NEWKEYS;
* a packet body is at most 4096 bytes and must have the right multiple-of-8 length before anything is
  allocated or decrypted; the MAC is checked in constant time before the body is decrypted;
* an all-zero X25519 result is refused; the exchange hash covers both versions and both KEXINIT packets;
* the connection ends before a sequence number can repeat under one key (`SSH_SEQ_LIMIT`);
* keys, shared secrets, passwords and private keys are wiped (`crypto_wipe`) as soon as they are used;
* random bytes (ephemeral keys, padding, cookies) come only from `ssh_port_random()`, which in the kernel is
  `random_bytes()`, the generator that gives nothing before it is seeded. `net_rand` is never used.

New in the library:

* **Client role** of the key exchange, with a `host_key_check` callback that is asked once, after the server
  has proved that it holds the key.
* **Re-keying** (`allow_rekey`): started after 1 GB or 1 hour, and answered when the peer starts it; carried out
  inside `ssh_recv()`. While it runs only key exchange messages go out: data waits (`ssh_can_send()`), short
  replies are held back and sent afterwards. The host key must be the same as in the first exchange.
  With `allow_rekey` off the behaviour is the server's old one.
* **Channels**: several session channels per connection, window flow control in both directions (the
  application states its buffer size and reports what it has consumed; a peer that sends more than its window
  is disconnected), stdout and stderr, EOF, close, exit status, requests as callbacks.
* **Keep-alive** for dead peer detection (`ssh_conn_alive`).

**The Rust binding** (`sdk/rust/meokit/src/ssh.rs`) covers the client side only: `Session` owns the library's
structures on the heap (they must not move), exposes handshake with a host key callback, the three login
methods, one session channel with requests, writes and a data callback, keep-alive and the exit status, and
erases keys and buffers when dropped; `Secret` carries passwords and private keys and erases itself;
`parse_private_key`, `new_private_key`, `known_hosts_check`, `known_hosts_line`, `fingerprint`,
`public_key_line` wrap the key helpers. It mirrors the C structures by hand, so drift is guarded against
twice. In every build, `sdk/include/ssh.h` and the binding assert the same structure sizes. In
`tools/ssh-host/run.py`, `rclient layout` compares sizes and offsets with the C compiler's
(`tools/ssh-host/layout.c`), and `tools/ssh-host/check-binding.py` compares the declared functions and
constants with `sdk/include/ssh.h`. The SDK's agent needs the server side and keeps its own binding next to
its code for now; the two can become one module here once both exist.

What the SDK agent links: `lib/ssh/*.c`, Monocypher, `sdk/lib/sha256.c` and five `ssh_port_*` functions. For a
process that is one archive, **`$(BUILD)/user/libssh.a`** (`user/libssh.mk`, with the port functions of
`user/ssh/ssh_port.c`), which the Rust programs already have on their link line in front of `libc3.a`; the
`ssh` program is its first user. It needs nothing from `net/sshd*`. A server built on the library is: accept a socket, fill a `struct ssh_transport`
(role, version, host key), `ssh_handshake`, `ssh_auth_serve` with its own key lookup (the pairing list) and
`password = NULL`, then `ssh_conn_poll` in a loop with `request` accepting only `subsystem` or `exec`.
`tools/ssh-host/server.c` is exactly such a server in about 220 lines, used for the host tests.

Requirements of the agent, and where they stand:

| Requirement | State |
|---|---|
| Server role with auth methods and request types as callbacks | new, in the library, host-tested |
| At least 2 channels at once, not counted as sessions | new (4 per connection), host-tested |
| Binary-safe streams of any length, flow control both ways, EOF, close, exit status | new, host-tested |
| Public key auth with the key lookup as a callback; fingerprint for a pairing prompt | generalised from sshd, host-tested |
| Peer address, lockout and a limit on connections that have not logged in, per listener | lockout table: generalised. The listener itself (accept, peer address, counting) stays with each program: it is 20 lines and differs between the kernel, a process and socket activation |
| No call into the shell, password check or pty | holds: the library includes only `kernel.h` (string functions), `sha256.h` and Monocypher |

**Not done yet:** `net/sshd.c` uses the library's wire and transport layers only. Its login loop, its single
channel and its lockout table are still its own copies of what the library now also has. Moving them over is
the next step, after the first step has passed the server tests in QEMU, so that a regression can be told
apart from the move.

## 4. The client

```
ssh [-p port] [-i keyfile] [-t|-T] [user@]host [command...]
ssh-keygen [-f file]
```

* **Host keys.** `~/.ssh/known_hosts`, one line per host (`host` or `[host]:port`), OpenSSH's plain format.
  Unknown host: the key's SHA256 fingerprint is shown and `yes` must be typed in full; anything else ends
  the connection. Without a terminal to ask on, an unknown host is refused. A known host whose key differs:
  a loud warning with both the offered fingerprint and the file, and the connection ends. There is no option to
  go on. A known_hosts file (or `~/.ssh`) that is writable by others or owned by someone else is not trusted:
  the client stops and says why.
* **Login.** Order: the key (`-i`, or `~/.ssh/id_ed25519` when it exists), then the password, up to three
  times, when the server offers it. The key file must belong to the user and be closed to group and others
  (mode 0600), otherwise it is refused with a message. **Keys protected by a passphrase are not supported**
  (OpenSSH encrypts them with bcrypt and AES, neither of which is in the tree); the client says so and goes
  on to the password. `ssh-keygen` creates `~/.ssh/id_ed25519` (0600) and `.pub` in OpenSSH's formats.
* **Terminal.** With no command (or `-t`) a pty is requested with the local window size (80x24
  when the terminal cannot tell) and `xterm-256color`. Keys go through unchanged (`app_raw`: Ctrl-C reaches
  the remote side), a size change is sent as `window-change`, and `Enter ~ .` ends a hung session. Leaving
  restores the terminal: raw mode ends with the app, and the client resets attributes and shows the cursor.
* **One command.** `ssh host command` runs it without a pty, passes standard input through until its end, and
  returns the command's exit status (255 for a connection or login failure, as OpenSSH does).
* **Time limits.** Connecting: 10 s (`c3_connect`). Key exchange and each login step: 30 s without an answer.
  After login: a keep-alive every 60 s of silence, and the session ends after three unanswered ones.
  A blocked send ends the connection after 30 s.
* **Re-keying** is on: see section 3.
* **Secrets.** Passwords, the private key and the text of the key file live in `Secret` buffers that are
  erased when they go out of scope; the session's keys and packet buffers are erased when the `Session` is
  dropped. Random bytes for a new key come only from the kernel generator (`c3apps::random`), which refuses
  until it is seeded; the library draws its own through `ssh_port_random`.

Limits: IPv4 only; one session per `ssh`; no agent, forwarding, `~/.ssh/config`, jump hosts, or hashed
known_hosts entries; servers that only offer RSA or ECDSA host keys cannot be reached.

## 5. Files

| File | Content |
|---|---|
| `sdk/include/ssh.h`, `lib/ssh/*.c` | the library |
| `net/ssh_port.c` | the five port functions for code in the kernel image (lwIP, `ticks`, `random_bytes`) |
| `user/ssh/ssh_port.c`, `user/libssh.mk` | the port functions for a process, and the rule for `libssh.a` |
| `sdk/rust/meokit/src/ssh.rs` | the Rust binding to the library (client side) |
| `rust/c3apps/src/apps/ssh.rs` | `ssh`, `ssh-keygen`, and the `Os` trait |
| `rust/c3apps/src/bin/ssh.rs`, `ssh-keygen.rs` | the two programs: `main` with the exit status |
| `rust/c3apps/src/apps/ssh_proc.rs` | `Os` for a process |
| `net/sshd.c` | the server, now on the library's wire and transport layers |
| `tools/ssh-host/` | host build of the library, a test client (`client.c`) and a test server (`server.c`), the Rust client on a host `Os` (`rust/main.rs`), the binding checks, and `run.py` |
| `tools/ssh-test.py`, `tools/ssh-term-test.py` | tests in QEMU: the server, the client from the serial console, and a session typed into the Terminal app |

## 6. Memory and size

One connection: `struct ssh_transport` 6.5 KB (4.1 KB of it the receive buffer, 1.4 KB the send buffer),
`struct ssh_conn` 200 bytes, a lockout table 128 bytes (measured on a 64-bit host build). The client allocates
about 6.7 KB for the session, plus the size of `known_hosts` (at most 32 KB) for a moment. The server's memory per session
grows by about 700 bytes (its own KEXINIT, the exchange hash state and the held-back replies, none of which it
needs while re-keying is off). Sizes on ARM64: the `ssh` program 76 KB, `ssh-keygen` 38 KB (each with its
part of the library and Monocypher linked in), `libssh.a` 158 KB before the linker drops what a program does
not use; the library inside the kernel image, for the server, about 12 KB of code. Stack: a running `ssh` used
5.2 KB of its stack when it ran inside the kernel image (measured with `ps`).

## 7. As a process

The library needs a socket number and five port functions; for a process they are in `user/ssh/ssh_port.c`
(the send and receive system calls, the receive with `MSG_DONTWAIT`, `millis`, `sleep_ms`, `getrandom`), and
`user/libssh.mk` builds the library, Monocypher, SHA-256 and that file into `$(BUILD)/user/libssh.a`.

The client as a process is `apps/ssh.rs` on `apps/ssh_proc.rs`. What that needed from the process layer and
was added with it: `app_input_ended()` (a program that must not wait in `getchar()` could not see the end
of a pipe), the real window size from `ioctl(TIOCGWINSZ)` (it answered 80x24 always), and `vfs_chmod()` and
`getuid()` in the C library. It finds its account in `/etc/passwd` by its user number, reads keys without
waiting (`key_pressed`, `getchar`), and edits the lines it asks for itself, because the terminal's own line
input always echoes and a password must not be shown. The server has one thread: one loop serves the
connection and the terminal, 5 ms apart when nothing happens. What a packaged server needs is in
[ssh-server-package.md, section 3](ssh-server-package.md#3-what-moves-out-of-the-kernel-image).

## 8. Status and tests

Host tests, run on a development computer (macOS, OpenSSH 10): `python3 tools/ssh-host/run.py` builds the library
with address and undefined-behaviour checking, and the Rust client with one `rustc` run, and runs 70 checks,
all passing:

* key formats: a key file written by the library is read by `ssh-keygen` and one written by OpenSSH by the
  library; fingerprints agree; a passphrase-protected key is reported as such; the known_hosts line the
  library writes is found by `ssh-keygen -F`;
* client role against stock `sshd`: first use, known host, changed host key (refused, nothing sent), key
  login, refused key, exit status, stderr, a command killed by a signal, 3 MB through `cat` in both
  directions with the same SHA-256, a pty request with a window size, re-keying started by either side
  every 256 KB with the data intact;
* server role against the stock `ssh` client: key login, refused key, refused command, pty and shell
  refused, the `meo-dev` subsystem, another subsystem refused, 3 MB both ways, three channels at once on one
  connection, a fifth channel refused while four are open, re-keying started by the client, and the
  disconnect when re-keying is off;
* library client against library server: password login, a fixed delay before a failure answer, the
  connection dropped at the fifth failure and the address locked out afterwards.

* **the Rust client** (`apps/ssh.rs` and `ssh.rs` unchanged, on a host `Os`), 29 checks: the binding matches
  the header; `ssh-keygen` (modes 0700/0600/0644, read back by OpenSSH, no overwrite); the first-use question
  (no, `y`, nobody to ask, yes), a known host, a changed host key, a `known_hosts` file others can write; a
  key file others can read, a passphrase-protected key, `-i`; password login with a wrong try first, and no
  prompt when nobody can be asked; exit status; 3 MB both ways; re-keying started by either side; `-t` with
  the window size; a login session with keys passed through and its exit status; `Enter ~ .`; `~` elsewhere.

In QEMU (ARM64, `main` e9bdff3 plus this work), all passing:

* `tools/ssh-test.py`, 97 checks: the server's 70 security checks, unchanged, on the library's transport; and
  27 checks of the `ssh` and `ssh-keygen` programs typed at the serial console against a stock OpenSSH server
  on the development computer: key files and their modes, the first-use question, a changed host key, refused
  logins, exit status, 2 MB across several key re-exchanges, piped input with its end, a login session on a
  pty, Ctrl-C passed through, `Enter ~ .`, and that nothing is left behind;
* `tools/ssh-term-test.py`: a login session typed into the **Terminal app**: the remote terminal has the
  window's size (24x80), `top` and `vi` work, maximizing the window is reported (32x99 on the other side),
  `exit` gives the keys back to the local shell. The screenshots it leaves show one thing that belongs to the
  Terminal app, not to ssh: it has no alternate screen, so what `vi` drew stays above the prompt afterwards;
* `tools/net-test.py`, 22 checks, among them the sockets of a C process and the kill checks of
  [network.md](network.md#ending-a-task-that-is-using-the-network).

Not covered: real hardware, servers other than OpenSSH. What is left to do is in
[ssh-server-package.md, section 9](ssh-server-package.md#9-tested-and-left-to-do).
