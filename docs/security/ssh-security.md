# SSH server: security review for running it by default

This review answers one question: **can the SSH server be on by default, for every user, in release images?**
It was asked because the SDK design (`docs/sdk/sdk-design.md` on branch `sdk`, section 5, **Planned**) wants to use the
SSH server as the on-device agent for development tools.

Short answer: **not as it is today on a real network. Yes for the QEMU development images, and yes for
release images once the conditions in [Recommendation](#recommendation) are met.**

**What this is and is not.** One reviewer read the code and wrote tests against a QEMU guest. It is a code
review plus regression tests, not a formal audit: no independent second reviewer, no cryptographer, no
coverage-guided fuzzing, nothing run on real hardware. The server is home-grown; however careful the code
looks, it has seen a tiny fraction of the scrutiny OpenSSH has, and that residual risk does not go away with
this document. A test that passes means "this input did not break this build", nothing more.

The first audit of this server was done on the ESP32 version. Its fixes are in the code reviewed here;
what it found and what is left of it is summarised in [The first audit](#the-first-audit).

**After this review (not yet re-tested):** version exchange, packet framing, key exchange and key derivation
moved, unchanged in what they check, from `net/sshd.c` to the SSH library (`lib/ssh/transport.c`, `wire.c`;
[ssh-client-design.md](../network/ssh-client-design.md)), where the SSH client uses them too. The server's authentication
loop, channel handling, teardown, host key and listener stayed in `net/sshd.c`. The moved code passes host
tests against stock OpenSSH in both roles (`tools/ssh-host/run.py`), but **the tests of this review
(`tools/ssh-test.py`) have not been run again on the OS since the move**: until
they pass, the results below stand for the code before it. The owner has since decided that the server is to
be an optional package, off unless wanted: [ssh-server-package.md](../network/ssh-server-package.md).

## Scope and method

Reviewed by reading, on `main` at `d6be469` plus the network branch (tests re-run on `f7b544e`):

| Code | What was looked at |
|---|---|
| `net/sshd.c` | version exchange, packet framing, key exchange, key derivation, the authentication loop, channel handling, session teardown, host key, listener |
| `net/sshd_auth.c` | configuration file, `authorized_keys` lookup, password check, lockout table |
| `kernel/users.c` | password hash format, salt, comparison, empty and locked accounts |
| `shell/cmd_user.c` | `su`, `passwd` |
| `shell/sh_interp.c`, `shell/sh_pipe.c`, `kernel/app.c`, `kernel/sched.c` | only how tasks started from a session are tied to it and ended |
| `net/scp.c` | read through for buffer and path handling; no finding, not tested beyond `tools/net-test.py` |
| `lib/random.c` | only the property the server relies on: no output before hardware entropy |

Tested with `tools/ssh-test.py` (see [Tests](#tests)): 70 checks against a guest booted for the purpose, with
a hand-driven SSH client (`tools/security/sshlib.py`) for malformed and out-of-order packets, and with the
stock OpenSSH client.

Not reviewed: Monocypher itself (vendored, unchanged), lwIP, the shell's command implementations, the web
server (which is also on by default and is not encrypted), the display server.

## What the server does today

| Topic | State |
|---|---|
| Algorithms | exactly one suite: `curve25519-sha256`, `ssh-ed25519`, `chacha20-poly1305@openssh.com`, no compression. Clients offering only older algorithms are refused. Strict key exchange (`kex-strict`, the Terrapin countermeasure) is required, not optional |
| Login methods | `publickey` (ssh-ed25519 only, from `~/.ssh/authorized_keys`) and `password`. `none` never logs in |
| Accounts without a password | **cannot log in over the network** (empty field in `/etc/shadow`), nor can locked accounts or unknown users; all three take the same time as a wrong password. A key login is still possible for such an account if a key was installed |
| Password storage | `$p5$`: PBKDF2-HMAC-SHA256, 5000 iterations, 16 random bytes of salt per password, compared in constant time; `/etc/shadow` is 0600 root. Minimum length 6 |
| Guessing | failure answered 2 s after the request; 3 failures end the connection (`MaxAuthTries`); 5 failures from one address lock it out for 30 s, doubling to 1 hour; 40 requests of any kind per connection |
| Before login | at most 2 connections that have not logged in (`MaxStartups`), 30 s in total to finish the login (`LoginGraceTime`, enforced on every read and write, so slow senders gain nothing), version line at most 2 KB, packets at most 4096 bytes with length and padding checked before anything is allocated |
| State machine | before login only the key exchange, then the `ssh-userauth` service request, then authentication requests are accepted; channel, global and service messages close the connection. After login a channel request needs an open channel |
| Host key | Ed25519, created at first start from the kernel generator, which blocks until it has hardware entropy; 0600 root; owner and mode checked at every start |
| After login | one session channel: shell or one command, as the user who logged in. No port forwarding, no agent forwarding, no sftp, no environment variables from the client. Re-keying: on request, and by the server after 1 GB or an hour |
| Listening | all interfaces, port 22 (`Port` in `/etc/ssh/sshd_config`); the [firewall](../network/firewall.md) opens it to the local network only while the service is enabled |
| Log | console and `dmesg`: each login with user, address and method; each failed attempt; each lockout; a missed login deadline. Never passwords or keys |

## Findings

Severity is judged for a device on a network that is not trusted.

| # | Severity | Finding | State (fixes are named by their commit subject) |
|---|---|---|---|
| 1 | High | A background job outlives its session and keeps using the freed session terminal | fixed: "sshd: keep a session's terminal until its background jobs are gone" |
| 2 | Medium | `su` to an account without a password needs nothing: a normal user becomes root while root has no password | fixed: "su: refuse an account that has no password" |
| 3 | Low | Owner and mode of an existing host key were not checked | fixed: "sshd: check owner and mode of the host key at every start" |
| 4 | High (design) | A normal user is not confined: everything runs in one address space | open |
| 5 | Medium | Few connection slots: one host can keep everybody else out | open |
| 6 | Medium | No re-keying | fixed: the server takes part and asks after 1 GB or an hour. Groups `teardown`; `tools/e1000e-test.py` |
| 7 | Medium | Listens on every interface with password login on | open, see recommendation |
| 8 | Low | Password hashing is cheap to attack offline | open |
| 9 | Low | A logged-in user can use up tasks and memory | open |
| 10 | Low | Protocol errors before login and refused connections are not logged; the log is in RAM | open |
| 11 | Low | A logged-in client that stays idle or stops reading keeps its slot | open |
| 12 | Info | A weak host key from an old disk cannot be recognised | documented |
| 13 | Info | Constant-time behaviour and entropy quality were not measured | not tested |
| 14 | Medium | Ending a task from outside (`task_kill`) could leave the system unusable | fixed in the kernel, independently of this review |

### 1. Background job outlives the session (High, fixed)

`command &` starts a task that is not a child of the session's shell. When the session ended, its
`struct ssh`, which contains the terminal (`struct tty`) the job writes to and reads from, was freed while
the job went on using it. The freed block has the size of a session, so the next login reuses it.
Reproduced in QEMU: a normal user started a job and logged out; root logged in; the job's output (here a
process list) appeared in root's session. The job's reads would take root's input in the same way. Any user
who can log in could do this, and with everything at kernel level a corrupted function pointer in that
block is code execution, hence High although it needs a login.

Fix: the memory of a finished session is kept until no task has its terminal any more
(`release_session()` in `net/sshd.c`); a closed session's terminal drops writes and reads as end of input.
Test: group `teardown`, which fails on the code before the fix.

A first attempt ended the jobs instead. It was dropped because of finding 14, and because a job that the
user put in the background on purpose should not die with the terminal.

### 2. `su` to an account without a password (Medium, fixed)

The server refuses accounts without a password, but `su` accepted them without asking. On a disk where an
administrator created a user with a password and left root as shipped (no password), that user logged in
over SSH and typed `su`: root. Fix: `su` refuses a target without a password and says to set one on the
console. Test: group `empty`.

### 3. Host key file not checked (Low, fixed)

A host key was loaded whatever its owner and mode. Now a key that is not a plain file owned by root stops
the server from starting, and a key that others can access is set back to 0600 and reported; a key that
could not be written completely is removed. Test: group `hostkey`.

### 4. A normal user is not confined (High as a design limit, open)

On `main` there are no processes: the shell, every command and every app run in the kernel's address
space at EL1. A session runs with the uid of the user, and the file system and the commands check it
(tested: a normal user cannot read `/etc/shadow` or the host key, write to `/etc`, change the SSH
configuration, add users, install software, reboot or end system tasks). But that is all there is. A single
memory-safety bug in any command or app that a logged-in user can start gives that user the whole machine,
and finding 1 was exactly such a bug.

Consequence: **until apps run as processes with the sandbox, treat every account that can log in as able to
take over the device.** The SDK rule "the agent acts as the user who signed in, not as root" describes file
permissions, not a security boundary. Owner: process layer and sandbox.

### 5. Few connection slots (Medium, open)

Two sessions in total (`MAX_SESSIONS`), two connections that have not logged in, a listen backlog of one,
and about 20 accepted connections per second. Two silent connections block every login for 30 s, and
repeating that keeps the service down; connections that arrive within the same few milliseconds are reset
(seen in the tests: a tool that opens two connections at once must retry). The lockout does not help, since
these connections never fail a login. It can be turned against the owner as well: everyone behind one
address shares one lockout entry, and in QEMU's user network every client is `10.0.2.2`.

Proposal (not done, it changes limits other workstreams rely on): 4 sessions; at most one connection that
has not logged in per source address; a backlog of 4.

### 6. No re-keying (Medium, fixed)

A session used one key for its whole life, and a client that asked for a new exchange was disconnected, which
cut off transfers after about 1 GB. The server now re-keys (`allow_rekey` of the library, which the host tests
in `tools/ssh-host/` cover): when the client asks, and by itself after 1 GB or an hour. The connection still
ends before a packet counter could repeat.

### 7. Listens on every interface, password login on (Medium, open)

There is no `ListenAddress`. On a real network the port is reachable by everything that can route to the
device, and password login is on by default. Guessing is slowed (see the table above) but not prevented: an
attacker with many addresses gets around a lockout table of 8 entries.

### 8. Password hashing (Low, open)

5000 PBKDF2 iterations with a 6-character minimum is weak if `/etc/shadow` is ever read. Stored hashes carry
their iteration count and are upgraded at the next login, so raising it is compatible; it costs login time.

### 9. Resources of a logged-in user (Low, open)

There are no per-user limits. The task table has 24 entries, about 15 of which the system uses: a user can
fill it with background jobs, which go on after the session, and then nobody can start a command. Each such
job also keeps about 10 KB of its closed session.

### 10. Logging (Low, open)

Failed and successful logins and lockouts are logged with the address. Not logged: connections refused for
`MaxStartups`, malformed packets and failed key exchanges. The log is the kernel ring buffer; it does not
survive a restart unless `syslogd` writes it out.

### 11. Idle sessions (Low, open)

TCP keep-alive ends sessions whose peer is gone and a 30 s send timeout ends a peer that stops reading, but
a logged-in client that simply stays connected holds one of the two slots indefinitely.

### 12, 13. Not verifiable here

A host key or password hash written by a build from before the current random number generator
([network.md](../network/network.md)) looks like any other: on such a disk delete the key and set the passwords again.
Timing was only measured end to end in QEMU (unknown user and wrong password: equal within 0.25 s); QEMU
says nothing about constant-time behaviour on real hardware. Whether a real machine's entropy source is good
was not examined: on QEMU it is the host's.

### 14. Ending a task from outside (Medium, fixed in the kernel)

`task_kill` used to mark a task as ended wherever it happened to be. While trying a fix for finding 1 that
ended the jobs of a closed session, a job ended right after its start (while it read its script) left the
server unable to accept logins. A logged-in user could reach the same call in two ways: the session's own
shell is ended 5 s after a dropped connection if Ctrl-C did not stop its command, and `kill` ends the user's
own tasks.

The kernel has since been changed, independently of this review, so that a task is never torn down while it
holds a kernel lock: the kill is noted and carried out when the last lock is released
([kernel.md](../kernel/overview.md)). Two consequences for the SSH server: a shell that was told to end may live a
little longer, which the fix for finding 1 already allows for (the session's memory stays until the task is
gone); and the 5 s rule is no longer a danger to the file system. The freeze was not provoked again on the
new kernel as a test of its own; `tools/ssh-test.py` passes on it.

## The first audit

Done on the ESP32 version of MeoOS, before the port to ARM64, by one reviewer with a black-box test client.
Its 17 findings, and where each stands in the code reviewed here:

| First audit | Finding | In today's code |
|---|---|---|
| 1, High | Heap exhausted without a login: every closed connection kept an lwIP control block for two minutes | fixed: `TCP_MSL` 3 s (`net/lwipopts.h`), 50 ms pause per accepted connection. Checked again by group `limits` |
| 2, High | A dropped connection left shell, session and slot alive while a command ran | fixed: Ctrl-C, then the shell is ended after 5 s. Group `teardown`. See findings 1 and 14 above for what that left open |
| 3, Medium | No overall deadline for the login phase | fixed: `LoginGraceTime`. Group `limits` |
| 4, Medium | Strict key exchange optional (Terrapin, CVE-2023-48795) | fixed: required. Group `preauth`. Clients older than OpenSSH 9.6 cannot connect |
| 5, Medium | A logged-in peer that stops reading blocked a send for ever | fixed: 30 s send timeout, TCP keep-alive (60 s idle, 10 s interval, 3 probes). Not re-tested here |
| 6, Low | Packet length not a multiple of 8, padding below 4 accepted | fixed. Group `preauth` |
| 7, Low | Channel messages without a channel; a maximum packet size of 0 made the server spin | fixed. Group `teardown` (the size 0 case was not re-tested) |
| 8, Low | Version line: deadline checked only when idle, no size limit | fixed: 2 KB, checked per byte. Groups `preauth`, `limits` |
| 9, Low | Session counters changed from several tasks without protection | fixed: interrupts masked around them. By reading |
| 10, Low | Host key created readable, then restricted; seed not wiped | fixed, and extended by finding 3 above |
| 11, Medium | A password with an embedded NUL logged in with the part before it | fixed. Group `auth` |
| 12, Low | Password salt from a weak source | fixed: `random_get()`, refused without entropy |
| 13, Low | PBKDF2 with 1000 iterations | raised to 5000, still weak: finding 8 above |
| 14, Medium | No re-keying; packet counters could wrap | the connection ends before a counter wraps (`SSH_SEQ_LIMIT`); re-keying has been added since: finding 6 above. The limit was only ever tested with a small test value |
| 15, Medium | Two session slots: denial of service | open: finding 5 above |
| 16, Low | A logged-in client that stays connected keeps a slot | open: finding 11 above |
| 17, Info | Oddities: IGNORE or DEBUG before the service request ends the connection; `pty-req` bodies are not parsed | unchanged, harmless. (`exec` commands may now be as long as a line typed at the shell, `CMDLINE_MAX`) |

Also checked then and still true by reading: public key requests with a signature over the wrong session
identifier, a replayed request, another user's key, wrong lengths or algorithm names do not log in; replayed,
skipped and reordered packets after the key exchange fail the authentication tag.

Of the tools of that audit only `tools/security/sshlib.py`, the hand-driven SSH client, is left: it is what
`tools/ssh-test.py` uses. Adding the other groups of malformed-packet tests it had (`mac`, `seq`, `order`,
`stall`, the public key cases of `auth`) to the ARM64 test is **Planned**; the old script is in git history.

## Checked without a finding

- Packet length, padding and string lengths are validated before use; sizes are bounded by fixed buffers
  (`SSH_IN_MAX` 4096, `SSH_OUT_MAX` 1400) and `ssh_put()` refuses to write past a buffer. No arithmetic on attacker
  lengths that can overflow was found.
- The authentication tag is checked in constant time before the packet is decrypted; the length is decrypted
  first, as the cipher defines, and is bounded before any read.
- Exchange hash covers both version strings, both KEXINIT payloads, the host key, both public values and the
  shared secret; an all-zero shared secret is refused; ephemeral and shared secrets and session keys are wiped.
- Public key login: the signature covers the session identifier and the whole request; key blob and signature
  lengths are exact; a key query without a signature is answered only for an authorized key and is delayed
  like a failure otherwise; `authorized_keys`, `~/.ssh` and the home directory must be owned by the user or
  root and not writable by others.
- User names from the network are reduced to the account alphabet before they are looked up or printed.
- Passwords with an embedded NUL, of 64 bytes or more, or with the "change password" flag do not log in.
- `/etc/ssh/sshd_config` is ignored unless it is a root-owned file not writable by others.

## Tests

    make SOC=qemu-virt BUILD=build-arm64
    tools/ssh-test.py build-arm64 [group ...]

| Group | Checks |
|---|---|
| `empty` | fresh disk: root with an empty or guessed password and with method `none` is refused, also with the OpenSSH client; `su` to the passwordless root is refused |
| `auth` | right password; second account; NUL in the password; over-long password; unknown user; bad user name; locked account; 2 s failure delay; third failure ends the connection; wrong service; equal timing; log lines |
| `preauth` | garbage and HTTP instead of a version; protocol 1; eight bad packet lengths; short padding; no strict key exchange; old algorithms only; extra packet inside the key exchange; zero and short public values; six kinds of channel, global and service messages before and during authentication (nothing is run); bad authentication tag; string longer than the packet; request cap |
| `limits` | third connection before login refused; silent connections closed at 30 s; one byte per second does not extend the deadline; 40 dropped connections leave no memory and no task behind |
| `privilege` | session uid; nine things a normal user must not be able to do; `su` needs the password; file modes; environment variables refused |
| `teardown` | dropped sessions free their slots; the output of a job from a closed session does not reach the next session (two ways) and the session's memory comes back when the job ends; channel request without a channel; window overrun; new keys on request |
| `lockout` | five failures lock the address before the key exchange; logged; free again after 30 s |
| `hostkey` | a host key made readable by others is closed and reported at the next start |

After each group a normal login must work and the console must show no exception. Result on the commit that
adds this document: all 70 checks pass (the count includes the boot and the health check after each group). The two
`teardown` checks for finding 1 fail on the code before the fix.

Not tested: public key logins (only read; they were tested in the first audit), real hardware, IPv6 (not
implemented), coverage-guided fuzzing, long runs, many source
addresses, the 2^32 packet limit with its production value, `scp` beyond a round trip.

## Recommendation

For the SDK design, in the order of how much they matter:

1. **QEMU development images: on by default is acceptable.** QEMU forwards the port to `127.0.0.1` of the
   developer's computer only, and no account can log in until a password is set or a key is written into
   the image.
2. **Release images on a real network: not on by default in the current state.** The blocking reasons are
   findings 4 (a login is a takeover), 5 (trivial denial of service), 7 (every interface, passwords on) and
   the absence of any independent review.
3. It becomes defensible when all of these hold:
   - **Nothing listens until somebody may log in.** While no account has a password and no
     `authorized_keys` exists, an open port offers an attacker the packet parser and nothing to the owner.
     Start listening when the first credential is created (first-boot password, or pairing from the screen).
   - **Keys only by default.** `PasswordAuthentication no` and `PermitRootLogin prohibit-password` as shipped
     defaults. A new computer is paired through a short, user-started window on the device itself (the
     Settings pane of the design), not by a password that stays valid on the network for ever.
   - **Local network only by default.** Done: the [firewall](../network/firewall.md) opens port 22 to the directly
     connected networks only; reaching the device from elsewhere is the user's choice.
   - **A visible off switch**, as the design already has, and a log the user can read.
   - **Processes and the sandbox are merged**, so that an account is confined by hardware and not only by
     checks inside commands (finding 4). Until then the documentation must say that remote access means
     full control.
   - **An independent review** of `net/sshd.c` and `net/sshd_auth.c`, and fuzzing of the packet parser,
     before the first release that ships it enabled.
4. Also wanted before release, but not blocking a careful start: more connection slots with a per-address
   cap (finding 5), a stronger password hash (8), per-user limits (9).

The alternative the design lists as B (a new daemon with its own protocol) would be worse on every point
above: this review is an argument for hardening the one server that exists, not for adding a second one.
