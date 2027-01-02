# Running Claude Code on MeoOS

Claude Code is Anthropic's command-line coding agent. It is not open source, it is not part of MeoOS and no image
contains it: a user who wants it installs it. This page says what MeoOS needs for it to run. Tried with version
2.1.358 (`linux-arm64`, glibc) in QEMU against a local stand-in for the API; signing in has not been tried, and
neither has real hardware.

## What it needs

| Need | Detail |
|---|---|
| Developer mark | a user who is not `root`, with the Developer switch on ([developer-mark.md](../security/developer-mark.md)); a session from the Terminal or SSH |
| Where the programs live | under `~/Developer`, or root-owned under `/usr` or `/opt` |
| Memory | Anthropic asks for 4 GB of RAM or more |
| C library | glibc and its dynamic linker in `/lib`: not part of MeoOS |
| Shell | a POSIX shell for its shell tool (`SHELL=/usr/bin/bash`); MeoOS's own shell is not one. `git` is optional |
| Search | `ripgrep` is inside the program |

There are no developer tools packages for ARM64 yet ([developer-tools.md](developer-tools.md) is amd64 only), so
the C library, the shell and `git` have to be copied in by hand.

## What does not work yet

- `bash` prints `Permission denied` for `/etc/bash.bashrc` and `~/.bashrc`: the sandbox does not let it read them.
- Some symbols of its interface are not in the system font and show as boxes.
- A change of the window size is not announced to it (no `SIGWINCH`).
- It starts slowly in QEMU without hardware virtualization.

## Where MeoOS supports it

Programs linked at fixed low addresses, `/proc/self/fd`, terminal settings (`termios`) and the other calls are in
[syscall-design.md](../kernel/syscall-design.md#programs-of-other-toolchains).
