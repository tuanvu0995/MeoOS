# The developer mark

A mark on a process that says: this program is one of the user's development tools, started by hand from their
own shell. Other parts of the system (the sandbox, the build tools) give such a process what a build needs. The
process layer only decides **which processes carry it**.

## Interface

| What | Where | Used by |
|---|---|---|
| `bool proc_is_developer(const struct proc *p)` | `include/proc.h` | anybody who treats a marked process differently. Read-only: only the process layer sets the mark |
| `void task_developer_session(void)` | `include/proc.h` | the shell of an interactive terminal or SSH session, on its own task: takes the mark if the user is not root and the switch is on |
| `bool task_developer(void)` | `include/proc.h` | the shell and whoever looks names up for it: does the caller (kernel task or process) hold the mark? |
| `bool perm_developer_enabled(uint16_t uid)` | `include/perm.h` | the process layer asks; the sandbox implements it: the per-user [Developer switch](sandbox-design.md#developer-tools), off until an administrator consents. The default in `proc/perm_default.c` says off |

A process's mark is in `struct proc.developer`, a shell task's in `struct task.dev_uid`. A program's mark is
decided while it is loaded, **before** its start-up stack is built and before `perm_proc_start()`, so both can
read it. `task_create()` never gives a new task the mark.

## Who gets it

The mark is decided anew **each time a program is loaded** (`devmark_decide()` in `proc/devmark.c`). All of
this has to hold:

1. Whoever starts the program may pass the mark on: it is the shell of an interactive session that has it, or a
   marked process.
2. The user is not root, and is the one the session or the process has the mark for.
3. The user's Developer switch is on, asked now.
4. The process is not restricted (`C3_sbx_restrict`, or started without permissions or with a rights mask), and
   is not a helper.
5. The program is a **file** in a developer place, checked on the opened file (which was opened without
   following a link): under `<home>/Developer` and owned by the user or root, or under `/usr` or `/opt` with the
   file and every folder above it owned by root and writable by nobody else. A program of the system image and
   an installed app (`/data/apps`) never qualify.
6. If it names a dynamic linker, that one is in a developer place or is root's alone; otherwise the program
   runs without the mark.

A program that fails one of these runs as it always would, without the mark.

**Sessions.** `task_developer_session()` is called by two: the pseudo-terminal's session, when it is an
interactive shell that a system program asked for (the Terminal; `pty_developer()`), and an SSH shell that has a
terminal. The serial console, `su`, a pty that was given a command line, SSH `exec`, services, cron and boot
scripts never call it.

## How it is passed on

The mark is copied by name, never by `task_create()`, so a daemon or a kernel thread cannot pick it up.

| From | To | Where |
|---|---|---|
| the shell | a command, each stage of a pipeline, a `&` job | `kernel/app.c`, `shell/sh_pipe.c`, `shell/sh_interp.c` |
| a marked process | `C3_spawn` (`proc_spawn()`) | `proc/exec.c` |
| a marked process | `vfork()`, `execve()` | `proc/execve.c` |

A script the built-in shell runs (`sh file`, `sh -c`, a script piped into `sh`) runs without the mark; `.`
(source) is part of the session and keeps it. A process that restricts itself loses the mark.

## What a marked process may do in the process layer

* **Start programs**, which an ordinary program may not (`devmark_may_start()`): only files in a developer
  place, with the execute bit, and only while the switch is on. No program of `/system`, neither by path nor by
  bare name, as a script's interpreter or as a dynamic linker: `-EACCES`.
* **Signals** reach itself and its descendants only; any other number is `-ESRCH`, so it does not learn which
  exist.
* **Process lists** (`/proc/tasks`, `/proc/procs` and the others that use `proc_may_see()`) show it itself and
  its descendants only.

Paths, devices and permissions are the sandbox's: [sandbox-design.md](sandbox-design.md#developer-tools).
The environment (`PATH`, `TMPDIR`) is set with the tools: [developer-tools.md](../packages/developer-tools.md).

## Limits to know

* The mark goes with the program file. A marked program still loads shared libraries and reads scripts, but
  only from where the sandbox lets it read: `~/Developer` and a few system folders
  ([sandbox-design.md](sandbox-design.md#developer-tools)). Whatever it takes from there runs with the tool's
  rights.
* Under `<home>/Developer` only the owner of the program file is checked, not its mode: a file of the user or of
  root that others may write is taken as it is. The folders between `~/Developer` and the file are not checked:
  who may write one of them can move files around there, but cannot change what a file of the user or of root
  holds, and a file of their own is refused.

## Tests

`tests/host/devmark_test.c` (the places and the `#!` line) and `tools/devmark-test.py` (QEMU, ARM64, and the PC with `ARCH=amd64`: who gets
the mark, the refusals, inheritance, signals).
