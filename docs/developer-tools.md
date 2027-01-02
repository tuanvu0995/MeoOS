# Developer tools

gcc, make, Python 3, git, bash and the programs a small project needs, on amd64. They are **not part of the system image**: the
administrator installs them, and the computer downloads them from Debian at that moment. MeoOS hosts, rebuilds
and signs none of it.

**Planned:** building as an ordinary user. That needs the whole developer mark
([developer-mark.md](developer-mark.md)): the switch, passing the mark on, and what a marked process may read and
write. Until then the tools are a download that a confined program cannot use: see
[What works today](#what-works-today). ARM64 has no list yet.

## The command

    su                           # only root can change the tools
    devtools install             # download (about 91 MB) and install (about 284 MB)
    devtools install rust        # after that: the Rust toolchain (about 180 MB to get, 900 MB on the disk)
    devtools install sdk         # after the first: the App SDK, `meoapp` (about 1 MB to get, 4 MB on the disk)
    devtools                     # says which versions are installed
    devtools remove              # take away everything the installs made

`devtools install <folder>` and `devtools install rust <folder>` take the packages from a folder that has them, under their names in the Debian
archive, for a computer without a network. Others may be able to write that folder, so each package is first copied
into `/data/downloads`, which only root can write, and the copy is what is checked and unpacked.

It is the Software app under a second name ([rust/software/src/devtools.rs](../rust/software/src/devtools.rs)),
whose `pkgcore` crate already has the downloading and unpacking of Debian packages ([codecs.md](codecs.md)).

## What is installed

[devtools/toolchain-amd64.list](../devtools/toolchain-amd64.list), compiled into the program, names one
snapshot of Debian testing: gcc, binutils, glibc with its headers, the kernel headers, make, dash, bash, coreutils,
grep, sed, git with HTTPS, Python 3 with its standard library (the build of MeoOS runs on it; no pip), and the libraries those
load. Each package has its size and SHA-256, and nothing of a package is
unpacked before both match.

Left out: the sanitizer libraries (`-fsanitize` does not link), iconv's extra character sets, Perl (and with it
git's Perl commands, such as `send-email` and `svn`), and every package's documentation, translations and
configuration files.

git gets no `git-<command>` name in `/usr/lib/git-core` for a built-in command: `git <command>` is the way to run
it. Debian has them as 142 links to one file, and one folder of senfs holds at most 995 bytes of names for one file.

The files go to `/usr` and `/lib64`, as root's. Files are taken only from `usr/`, `lib/`, `lib64/` and `bin/` of a
package; a name that is absolute, holds `..` or a line break stops the install. Each link of a Debian package is a **hard link** to the
file it leads to (the list was made before MeoOS could make symbolic links, [links-design.md](links-design.md));
the list names them. Two that Debian makes when it configures a package are there too: `/usr/bin/cc` and
`/usr/bin/sh`.

Every name is written to `/var/lib/devtools/made` before it exists. From that record:

* a file that the command did not make is never replaced (the install stops and names it);
* an install that stopped half-way is continued by running it again;
* `devtools remove` deletes what was made, and no folder that holds anything else.

A newer list is installed after `devtools remove`.

## Rust

[devtools/rust-amd64.list](../devtools/rust-amd64.list) names the archives of one release of the Rust project,
with their size and SHA-256: `rustc`, `cargo`, and the standard library for the computer itself
(`x86_64-unknown-linux-gnu`) and for the two targets MeoOS is built for on a PC (`x86_64-unknown-none`,
`x86_64-unknown-linux-musl`). They are downloaded from static.rust-lang.org, or taken from a folder, and checked
and unpacked exactly as the Debian packages are. Only `bin/`, `lib/` and `libexec/` of an archive are unpacked,
into `/usr`: rustc finds its libraries beside itself, so it needs no `rustup` and no `RUSTUP_HOME`.

The gcc tools come first: rustc links with gcc and runs on Debian's glibc. A newer release is installed after
`devtools remove`, which takes away both.

Left out: `rustup`, rustfmt, clippy, the documentation and every other target (ARM64 kernels cannot be built).

## The App SDK

[devtools/sdk.list](../devtools/sdk.list) names one commit of the [App SDK](https://github.com/tuanvu0995/meoos-sdk)
with the size and SHA-256 of its archive, which GitHub makes of that commit. It is checked like every other download,
or taken from a folder under the name the list gives, and unpacked into `/usr/share/meoapp`, as root's.
`/usr/bin/meoapp` is a script that runs it with the installed Python. It sets what a developer's computer would
not: `MEOAPP_ARCH=amd64`, `CROSS=x86_64-linux-gnu-` (Debian's names of the compiler) and
`MEOAPP_BUILD=~/Developer/.cache/meoapp`, since that folder of the SDK cannot be written and a marked program may
not write in `~/.cache`. Building an app also needs `devtools install rust`, and the work is done under
`~/Developer`, which appears when the user first runs one of the tools.

Checked on amd64 in QEMU as a developer-enabled user with no variables set: `meoapp new`, `build` and `package`
(first build about two and a half minutes, emulated). Without `--key` the package is signed with a test key made on
that computer, which `pkg` refuses (`signature check failed`). Signed with the test key of a `TESTS=1` image
(`meoapp package --key <file>`), it installed with `pkg install` and the app opened on the desktop.

## /bin/sh

`/bin` is not a folder on the disk: it lists the commands of the system, and MeoOS's own shell is one of them.
Other programs run `/bin/sh` for their command lines (`system()`, `popen()`, make). For a program's path,
`/bin/sh` leads to `/usr/bin/sh`, which is dash, **an ordinary program of the disk**, not the system's shell
(`proc_realpath()` in `proc/syscall.c`). Without the tools there is no `/usr/bin/sh` and nothing changes.

In a MeoOS shell, `sh` is still its own built-in.

## Which sessions, and their environment

Only the shell of an interactive terminal or SSH session takes the developer mark
([developer-mark.md](developer-mark.md)).

For a marked shell, a name that is no system app and no installed app is looked for in `/usr/bin`
(`proc_resolve()`), so that `gcc` and `make` are found. A marked program starts with
(`proc/devenv.c`; what its parent already set stays):

| Variable | Value |
|---|---|
| `PATH` | `/usr/bin:/bin` |
| `TMPDIR` | `~/Developer/tmp` |
| `CARGO_HOME`, `RUSTUP_HOME` | `~/Developer/.cargo`, `~/Developer/.rustup` |
| `XDG_CACHE_HOME` | `~/Developer/.cache` |
| `SSL_CERT_FILE` | `/etc/ssl/certs/ca-certificates.crt`: cargo looks for the certificates by way of `/etc/ssl`, which is closed to a marked program; this file is not |

`~/Developer` and its `tmp` are made at the first such start. A marked program gets no private app folder
(`C3_APPDATA`).

## git and bash

Checked on amd64 in QEMU, in an SSH session with the developer mark, in a folder under `~/Developer`: init, add,
commit, log, status, diff, branch, merge, stash, gc, fsck; clone over HTTPS; clone, push and pull between folders;
bash with arrays, pipes, subshells, command substitution, here-documents, traps and background jobs.

What does not work:

* **A script that starts with `#!/bin/sh`** cannot be started by a marked program (`Permission denied`). So git
  hooks and the git commands that are shell scripts, `git submodule` among them, fail. `#!/usr/bin/sh` and
  `#!/usr/bin/bash` work.
* `#!/bin/bash` is not found (`bad interpreter: No such file or directory`).
* bash process substitution, `<(command)`: there is no `/dev/fd`.
* git over SSH: a marked program may not start the system's `ssh`, and no other is installed.
* There is no editor and no pager among the tools: give `git commit` its message with `-m` or `-F`.
* git warns that it cannot read `/etc/gitattributes` and `/etc/mailname`, which are closed to a marked program.
  `GIT_ATTR_NOSYSTEM=1` takes the first warning away.

## Making the list

    python3 tools/devtools-list.py --snapshot <time> --keyring <Debian's archive keys> \
        -o devtools/toolchain-amd64.list

It checks the signature of the snapshot's index, follows the dependencies of the packages named at its start,
and fails when an installed program needs a library that none of them holds.

    python3 tools/devtools-sdk-list.py          # the commit the sdk/ submodule is at
    python3 tools/devtools-rust-list.py --version <release> --keyring <the Rust signing key> \
        -o devtools/rust-amd64.list

It checks the signature of the release's manifest and that every archive is the one the manifest names.

## What works today

git and bash: [git and bash](#git-and-bash). The tree the list makes compiles and links C programs and runs `make` with a shell and pipes (checked on Linux,
with `/bin/sh` added). On MeoOS the programs are started as programs of the disk, which the sandbox confines
([sandbox-design.md](sandbox-design.md)): gcc cannot start its compiler or read the headers. **Planned:** the
developer mark lifts that for work in `~/Developer`.
