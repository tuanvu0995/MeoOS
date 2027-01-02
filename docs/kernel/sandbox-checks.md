# Where a system call is checked, and how the user is asked

Which code says no to a sandboxed or restricted process, in what order, and how a permission question gets to
the screen. The permissions, the manifest and the path rule are described in
[sandbox-design.md](../security/sandbox-design.md). This page assumes [system-call-path.md](system-call-path.md).

**Covers:** `proc/syscall.c` (`dispatch`, `user_path`), `proc/restrict.c`, `proc/sys_restrict.c`,
`include/perm.h`, `kernel/sandbox.c`, `kernel/sandbox_sys.c`, `net/net_syscalls.c` (`allowed`),
`rust/c3apps/src/apps/permd.rs`. Change this page together with those files.

## Three kinds of process

| Process | How the kernel knows | Checked by |
|---|---|---|
| system app (from the system image) | `p->is_system` | its own rules only: no sandbox, never a question |
| sandboxed app (any other program) | not `is_system`, `p->sandbox` | permissions, path rule, mode bits |
| restricted or masked (also a system app) | `p->restrict_level`, `p->deny` | a table of allowed calls, checked first |

Kernel tasks (shell, services) make no system calls and are not checked.

## The gates, in order

```mermaid
flowchart TB
    c["dispatch(), proc/syscall.c"] --> n{"known number?"}
    n -- no --> e1["ENOSYS"]
    n -- yes --> r{"restricted or masked:<br/>restrict_allows?"}
    r -- no --> e2["EPERM"]
    r -- yes --> net{"no-network mask and<br/>class is PERM_NETWORK?"}
    net -- yes --> e3["EACCES"]
    net -- no --> cl{"entry has a class and<br/>not a system app?"}
    cl -- "yes: perm_check" --> ask["allow, ask, or EACCES"]
    cl -- no --> h["handler: its own checks"]
    ask -- allowed --> h
    h --> v["VFS: owner and mode bits"]
```

`C3_batch` sends each contained call through the same `dispatch`.

- **The restriction table** (`proc/restrict.c`) lists what such a process may call, and which arguments (no
  `PROT_EXEC`, only some `ioctl` requests). Everything else is `-EPERM` with no question.
  Levels and masks: [sandbox-design.md](../security/sandbox-design.md#restricted-processes), [helpers.md](../packages/helpers.md).
- **A class** is named in the `SYSCALL()` registration. `perm_check` maps it to a permission with
  `class_to_perm`. `PERM_SYSTEM` maps to nothing, so a sandboxed app always gets `-EACCES`.

## Checks inside the handlers

A call registered with `PERM_NONE` can still be checked, because the answer depends on its arguments.

| What | Where | Check |
|---|---|---|
| any path argument | `user_path` and the `*at` calls | no-files mask, then `perm_check_path` |
| sockets by family | `allowed()` in `net/net_syscalls.c` | local families pass, others need `PERM_NETWORK` |
| incoming connections | `may_listen()` in `net/net_syscalls.c` | `listen`, `accept`, raw sockets and datagram binds to a chosen port also need `PERM_NET_LISTEN` ([network.md](../network/network.md#incoming-connections)) |
| device files | `sys_openat` | a device may name its own class (`devfile.perm`) |
| sound (`AUDIO=1` builds) | `audio/dev_dsp.c` | opening to record asks for the microphone |
| starting a program | `sys_launch`, `sys_spawn` | `perm_check_launch`, installed apps spawn only their helpers |
| settings, per key | `proc/sys_c3.c` | `perm_check_setting` (never asks) |
| signals and kill | `send_to` in `proc/signal.c` | own process and children, else `PERM_SYSTEM` |
| windows | `proc/sys_c3.c` (`own_win`) | only windows the process created |
| sandbox calls | `kernel/sandbox_sys.c` | changing grants: `prefs` only, answering: `permd` only |

`perm_check_path` asks `sbx_core_path` first. It answers `SBX_PATH_OK`, `SBX_PATH_NEVER`
([path rule](../security/sandbox-design.md#path-rule)) or the permission that is needed. The kernel checks and uses its
own copy of the path, so another thread cannot change it in between.

## How a question reaches the user

The asking task stays inside its system call. For an undecided permission, `ask()` in `kernel/sandbox.c` refuses
without a question when the process has no window or is a helper. Otherwise `prompt()` runs:

```mermaid
sequenceDiagram
    participant A as App task in prompt()
    participant Q as Question queue (sandbox_core.c)
    participant D as permd (system app)
    participant U as User

    A->>Q: sbx_pq_ask
    A->>D: prompt_app_start, if not running
    D->>Q: C3_sbx_prompt_wait, sbx_prompt_wait
    D->>U: window with the app name and id
    U->>D: Allow or Deny
    D->>Q: C3_sbx_prompt_answer
    A->>Q: sbx_pq_poll, every 50 ms
    A->>A: set_grant, save /etc/sandbox.db
    A-->>A: the call goes on, or returns EACCES
```

- A question is shown only while the session is active and the asking user is at the screen (`can_ask`).
- A dismissed, expired or unshowable question refuses this call and stores nothing, so it is asked again later.
- `permd` is started as root from `/system/apps/permd` only.
- A kill ends the asking task where it sleeps, and the queue drops its stale question. A signal does not end the
  wait: its handler runs after the answer.

Queue limits and timeouts: [the first-use prompt](../security/sandbox-design.md#the-first-use-prompt).

A system service can also ask for another app (`C3_sbx_request_for`), without the window condition.

## Not checked yet

- On amd64 there are no user processes, so none of this applies there.
