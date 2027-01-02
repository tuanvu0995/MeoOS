# Security

What protects what in MeoOS today, what does not, and what is being built. SSH protocol details are in
[ssh-security.md](ssh-security.md).

**Read this first.** MeoOS has had internal review only. Parts of this document were written against earlier
versions and have not all been checked again; where it disagrees with the code, the code is right. A test that
finds no crash never proves that code is secure. Do not expose MeoOS to an untrusted network.

## Security model today

| Boundary | State |
|---|---|
| Between apps, and between apps and the kernel | each app is a user process with its own address space and reaches the kernel only through system calls; installed apps run in a permission sandbox ([sandbox-design.md](sandbox-design.md)). The kernel, drivers, display server and shell commands share one address space: code linked into them is trusted |
| Between users | Unix owners and modes on every file, checked by the VFS; root-only commands; a user can signal only their own tasks. These bind the built-in commands, not arbitrary code |
| System image against modification | enforced: code and read-only data are mapped read-only, writable memory is non-executable; on an A/B disk the block driver refuses writes to the system slots ([immutable.md](../system/immutable.md)) |
| System updates | enforced: Ed25519-signed images, verified before writing, after writing and at boot, with rollback ([updates.md](../system/updates.md)). No hardware root of trust: whoever replaces the loader wins |
| Driver modules (`MODULES=1` only) | enforced: signed by a vendor key, or by a signer of the added repository it came from (only with an administrator's consent that names the address, and not checked by MeoOS), built for this kernel's interface, newer than the system image's own and not older than one installed before, checked at install and at every start; root installs, or an administrator with the password. A loaded module has all rights of the kernel. In a kernel built for a GPU module, **every** module can import what the GPU driver needs: GPU pages, copies to and from the calling process, registers of a PCI device, the deadline of the GPU guard ([list](../drivers/gpu-driver-module.md#security)) ([driver-modules.md](../drivers/driver-modules.md)) |
| Network, inbound | SSH with password or public key, per-address lockout; firewall rules and a per-source connection limit for `sshd` and `httpd`. HTTP has no TLS and no authentication |
| Network, outbound | `wget` speaks HTTPS and verifies certificates ([https-design.md](../network/https-design.md)); plain `http`, NTP and DNS are unauthenticated. The `ssh` client checks host keys against `~/.ssh/known_hosts` and stops when a known host's key changes ([ssh.md](../network/ssh.md#client)) |
| Folder sharing (off until used) | HTTP and WebDAV with Digest authentication, **not encrypted**; local network only; the server is confined to the shared folders ([sharing.md](../network/sharing.md)) |
| Secrets at rest | passwords are salted PBKDF2-HMAC-SHA256 hashes in `/etc/shadow` (root only). Nothing else on the data partition is encrypted |
| Randomness | ChaCha20 generator seeded from virtio-rng or the CPU; keys, salts and nonces get nothing until it is seeded ([network.md](../network/network.md)) |
| Physical or console access | out of scope: the serial console offers a login, root has no password on a fresh disk, the disk image is plain |

### A system program with a linker from outside

A program of the system image has a standing that no file of the disk may borrow, so the loader refuses one that
names a dynamic linker (`PT_INTERP`). The one exception is for a program that runs libraries the system does not
ship, such as the codec reader of [sandbox-design.md](sandbox-design.md) (**Planned**: the program does not exist
yet). All of this must hold (`proc/exec.c`):

| Condition | Else |
|---|---|
| it was started with all of `NO_FILES`, `NO_NET`, `NO_WINDOWS`, `NO_SPAWN` (`C3_SPAWN_MASK`), and the linker is not under `/system` | not a program (`ENOEXEC`), as for any system program |
| the linker is there | `ENOENT` |
| `perm_loader_allowed(p, path)` says yes to the resolved path (the default says no), there is no link on the way, the opened file is a regular file of root's that nobody else may write, and so is every folder above it | `EACCES` |

A program that passes **stops being a system program before anything is mapped**: `is_system` is clear, it gets no
record in the sandbox (every permission is refused, nobody is asked), it is confined like an installed app, and it
is held to the code rules of one: it cannot generate code, and may run only what a file of installed code holds
(`/data/apps`, `/data/codecs`, `/lib`, `/lib64`, `/usr/lib`, root's and not writable by others). The mask already
keeps it from `vfork` and `execve`. The libraries its linker opens are held to the file rule; the rule for
executable mappings looks at the file and its place, not at the owners of the folders above it.

`C3_spawn` has already returned when the load fails: the child's status is exit code 127 and the console names the
error number.

### Input trust

Apps can tell real input from injected input, and injected input cannot answer a trusted window
([gui.md](../graphics/gui.md#injected-input-and-trusted-windows)). `win_inject()` is the only way in for input that is
not from a device; everything it produces carries `WIN_EV_INJECTED`; it is dropped while the session is not
active, when it would reach a window marked with `win_set_trusted()`, and for keys while such a window is on
screen; it cannot restart, shut down or log out. While the pointer is where injected input left it, a real
click on a trusted window is dropped too, until the pointing device reports motion: a prompt that opens under
a parked pointer is not answered by accident.

What this covers today: on ARM64 an app is a process, has no system call that injects input, and cannot
write the kernel's event queues, so it cannot forge or remove the flag; the only callers of `win_inject()`
are in the kernel image, and `kernel/sandbox.c` refuses them unless the *Remote development* switch is on
and the session is active. What it does not cover: code linked into the kernel image (services, the C
commands) can call or bypass all of it; input sent
by the virtual machine's host (QEMU's `input-send-event`, VNC) is real input to MeoOS; and no window is
marked trusted yet. The Rust toolkit does not expose the flag yet.

Screen capture goes through one privacy function: a capture marked remote (`WIN_SHOT_REMOTE`) shows trusted
windows as flat blocks and nothing at all while the session is not active
([gui.md](../graphics/gui.md#screenshots)). Apps capture through `win_capture()` only: system apps and apps the user granted Screen Recording (a
third-party app is asked, and can be switched off again), never behind a locked screen, and trusted and private
windows are never in the picture. A capture by an app that is not part of the system shows the screen sign in
the top bar ([gui.md](../graphics/gui.md#capture)).
`win_screenshot()` has no system call, so no app can call it; the caller
chooses the flag, so the shield protects only where the kernel code that serves a remote user sets it.

## What is being built

These are decided directions. None is merged; the design docs on each branch are the authority.

| Change | State |
|---|---|
| Each app is its own process with private memory, reaching the kernel only through system calls | In progress on branch `processes` ([syscall-design.md](../kernel/syscall-design.md)) |
| Permission sandbox for installed apps: declared in the app, asked on first use, switched per app in System Settings > Privacy; system apps (shipped in the read-only system image) are exempt | In progress on branch `sandbox` (`docs/security/sandbox-design.md` there) |
| Signed app packages installed onto the data partition, keys compiled into the system image | In progress on branch `packages` ([packages.md](../packages/packages.md)) |
| Private data per app and per user in `<home>/.appdata/<id>/` (handed to the app as `C3_APPDATA`), the one place a sandboxed app may always write | In progress on branches `packages` and `sandbox` |
| A system vault for secrets, encrypted on the data partition and opened with the login password | KeyApp, a process of its own on ARM64; built and tested in QEMU ([keyapp-design.md](keyapp-design.md)) |
| Web passwords of a browser: saved and filled one at a time, after the user agrees in a KeyApp window; the app gets only what it saved, and only vendor-signed packages may ask | Built; tested in QEMU ([keyapp-design.md](keyapp-design.md#65-web-passwords)) |
| Graphical login, lock and logout | In progress on branch `login` |
| HTTPS (TLS client) | Built as a library for programs (`rust/c3https`) on rustls and `ring`; used by `wget` ([https.md](../network/https.md)) |

Until the process model is merged, the sandbox checks and the vault protect only against code that goes
through the kernel API: an app in the same address space can bypass them. Both design docs say so.

## Findings

Numbers are kept from the original review so that references stay valid; numbers that concerned only ESP32
hardware were dropped. "Code" means the state was confirmed in the current source.

| # | Finding | Severity | Where | State today |
|---|---|---|---|---|
| 1 | One slow HTTP client could block every other | High | `net/httpd.c` | mitigated: 8 s request deadline, 2 s idle limit, 3 worker tasks (code). Three slow clients still delay others for up to 8 s |
| 2 | HTTP has no TLS and no authentication; example routes change state on a plain GET | High if exposed | `net/httpd.c`, `apps/sysmon.c` (`/api/led`, `/api/sysmon`) | **partly fixed.** The example routes (`apps/sysmon.c`) were removed from the image; HTTP itself still has no TLS and no authentication |
| 3 | TCP initial sequence numbers were predictable | High | `net/lwipopts.h`, `net/netrand.c` | fixed: sequence numbers and protocol ids come from the kernel generator (code). Without any entropy source the stack falls back to a weak generator and logs a warning |
| 4 | A SYN flood makes a port unreachable | Medium | lwIP | mitigated only by lwIP dropping a half-open connection after 20 s; a sustained flood still keeps a port down: no SYN cookies |
| 6 | A user could fill the task table | Medium | `kernel/sched.c` | fixed: the last 6 slots are for root (`ROOT_RESERVE`, code); the slot of a process group whose leader has ended is not counted as free (`pgrptest hold`) |
| 7 | `/etc/shadow` could be truncated on a full disk or power cut | High | `kernel/users.c` | fixed: written to a temporary file and renamed (code). Power cut not tested |
| 8 | `useradd` on a full disk is not atomic across `passwd`, `shadow` and the home directory | Low | `shell/cmd_user.c` | open; the half-created account is locked |
| 9 | Weak password hashing parameters | Medium | `kernel/users.c` | fixed: 16-byte random salt, 5000 iterations, older hashes upgraded at login (code). 5000 was chosen for a slow microcontroller and is low for this hardware |
| 10 | Login timing revealed whether a user exists | Low | `shell/cmd_user.c`, `net/sshd_auth.c` | fixed: unknown users cost a full dummy hash (code) |
| 11 | The old `pack` system fetched code over plain HTTP | High | `net/pack.c`, `kernel/pkg.c` | fixed: removed. Apps now come as signed files, checked before anything runs ([packages.md](../packages/packages.md)) |
| 13 | An endless CPU-bound command starved other tasks; root cause not found | Medium | scheduler | mitigated for `cat` only (it yields, code). **Not re-tested** on ARM64; the scheduler has since gained a boost for tasks that wake up |
| 14 | Output redirection ignored write errors | Low | `shell/sh_interp.c` | fixed (code) |
| 15 | No disk quota: any user can fill the data partition | Medium | filesystem | open |
| 16 | `burn` and `crash` could be run by any user | Low | `shell/cmd_sys.c` | fixed: root only (code) |
| 17 | NTP answers are unauthenticated | Medium | `net/ntp.c` | open by design: a random nonce and sanity checks stop off-path forgery (code); an on-path attacker or whoever controls DNS can set the clock, and with it trigger cron jobs |
| 18 | The firewall failed open | Low | `net/firewall.c` | fixed: inbound traffic is refused by default, and a damaged rule file leaves the firewall on ([firewall.md](../network/firewall.md)) |
| 19 | `/proc` files and some `/etc` files are readable by every user | Low | | accepted; `/proc/hardware` and `/proc/modules` are refused to confined and restricted processes |
| 20 | No memory protection | High | architecture | open until the process model is merged |
| 21 | SSH lockout can be used to lock out someone who shares an address | Low | `net/sshd_auth.c` | accepted: 5 failures lock an address for 30 s, doubling up to an hour |

Findings added by this re-check:

| # | Finding | Severity | Where | State |
|---|---|---|---|---|
| 22 | A fresh disk has `root` with no password, and the serial console and the graphical desktop need no login | Medium | `kernel/users.c` | by design for development. `sshd` refuses accounts without a password, and `su` from another account to one without a password is refused too (a user who came in over the network must not reach it). The login screen and the rules for such accounts: [login-lock.md](../ui/login-lock.md) |
| 23 | The desktop runs every app as the user who started the display server (root) | Medium | `kernel/init.c`, `gui/compositor.c` | open until the login work and the process model are merged |
| 24 | The watchdog and crash record give no protection or evidence on QEMU | Low | [reliability.md](../system/reliability.md) | open: needs platform support |

## Using it safely today

- Run it in QEMU with the default user-mode network: the guest's ssh and http ports are forwarded to
  `127.0.0.1` on the host only.
- Set a root password (`passwd`) before using ssh; prefer key login (`PasswordAuthentication no` in
  `/etc/ssh/sshd_config`, key in `authorized_keys`; see [ssh.md](../network/ssh.md)).
- If the guest is ever bridged to a real network: the [firewall](../network/firewall.md) already refuses everything but
  the enabled services from the local network. To narrow ssh further, deny it and allow the sources you trust
  (first match wins), then check with the `firewall` command:

      firewall allow from 203.0.113.0/24 to sshd      # a network you trust
      firewall deny from any to sshd

- Treat every app and command in the image as fully trusted code.

What to watch: `firewall` (rules, open services, dropped and over-limit counters), `logread` (`[sshd] failed ...`,
`locked out`, `[firewall] ...`), `free` (should be flat), `ps` and `top`, `df`.

## What is missing before it could face a network

1. Memory protection between apps and the kernel (in progress).
2. TLS, and authentication for anything served over HTTP.
3. An independent review, starting with the SSH server.
4. SYN-flood resistance or a device in front that provides it.
5. Disk quotas and per-user resource limits.
6. A root of trust below the stage loader.

## Tests

| Script | Covers | State |
|---|---|---|
| `tools/update-test.py` | signed updates, refusal of bad images, rollback | runs on ARM64 |
| `tools/module-qemu-test.py` | driver modules: changed byte, third-party key, other interface, older format, equal or older version, ordinary user, a driver that faults at its start or later | runs on amd64 |
| `tools/ssh-test.py` | SSH server: empty passwords, login and pre-login packets, limits, privileges, teardown, lockout, host key; the system's own `ssh` client; Ctrl-C to the foreground group (`interrupt`, needs `make TESTS=1`) | runs on ARM64, passes; `interrupt` passed on ARM64 before process groups were moved onto their present base, and has not run since or on amd64 |
| `tests/cases/19_permissions.py`, `20_diskfull.py` | what an ordinary user cannot do; a full data partition | run on ARM64, passes |
| `tests/cases/21_http_firewall.py` | paths out of the web folder, malformed and oversized requests, idle and slow clients, firewall rules and the per-source limit | run on ARM64, passes |
| `tests/cases/22_raw_packets.py` | broken headers, fragments, SYN, ARP and UDP floods, random frames | run on ARM64, passes |

Not covered by any of these (they were in the removed scripts of the earlier system, or are **Planned**): more
malformed SSH packets (`mac`, `seq`, `order`, `stall` groups), stopping the app that owns a web route while a
request is inside it, the quality of the random numbers, upgrades of old password hashes, and concurrent
changes to the account files. The old package system, over-the-air update, Wi-Fi and GPIO commands those scripts
also probed no longer exist. A passing run says these inputs did not break this build; it is not proof of
security. `tools/security/sshlib.py`, the hand-driven SSH client of those
scripts, stays: `tools/ssh-test.py` uses it.

## History

