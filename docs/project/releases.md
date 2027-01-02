# Releases and version numbers

How MeoOS releases are numbered, branched and tagged, and what the code does with version numbers today.

**State:** the numbering rule below is decided, and one version number set by make's `VERSION` is in the code
([today](#what-the-code-does-today)). There is no release, release branch or release tag yet.

## The numbering rule

A version has three parts, `MAJOR.MINOR.PATCH`.

| Release | Example | What it is |
|---|---|---|
| Before the first stable release | `0.1.0`, `0.2.0` | development versions; nothing is promised to stay compatible |
| Major | `1.0.0`, `2.0.0`, `3.0.0` | a large release, called MeoOS 1, MeoOS 2, MeoOS 3; `1.0.0` is the first stable one |
| Minor | `1.1.0`, `1.2.0` | new features between two major releases |
| Fix | `1.0.1`, `1.0.2` | fixes only |

Versions compare **as numbers, part by part**, never as text: `1.0.10` is newer than `1.0.9`, and `1.10.0` is
newer than `1.9.0`.

## Release version and build number

The release version changes **only when the project owner creates a tag and a release**. Do not raise it for a
test build, a merge or a fix that has not been released. Builds between two releases share the version and differ
by their build number, which is made from the date ([updates.md](../system/updates.md#build-numbers)).

## Branches and tags (Planned)

- `release/1` is created when `1.0.0` is released and holds the 1.x line; `release/2` follows with `2.0.0`.
- Every release is a tag on its release branch: `v1.0.0`, `v1.0.1`, `v1.1.0`. A tag is never moved. A mistake
  in a release is corrected by the next fix release.
- A fix is made on the default branch first and then picked onto the release branch, so that the next major
  release has it too.

## What a fix release may contain

- Fixes of bugs and security problems, with their tests and docs.
- **No** new features.
- **No** change of a format or an interface: on-disk and package formats, update images, system calls, the
  headers programs are built with, the window API, command output that scripts read.

A fix that cannot be made within these limits waits for a minor or major release.

## What the code does today

The system has **one version**, `X.Y.Z`, set by make's `VERSION` (default `0.1.0`):

```
make BUILD=<dir> VERSION=1.0.1
```

`VERSION` becomes two things, through a header generated in the build directory (`gen/c3version.h`), so that a
changed `VERSION` rebuilds what shows it:

| Name in C | Value for `VERSION=1.0.1` | Meaning |
|---|---|---|
| `C3OS_VERSION` | `"1.0.1"` | what the system says it is |
| `C3OS_SYSVER` | `1048577` | the same version as a number, which A/B updates compare |

`SYSVER`, the separate update number of earlier builds, is gone: a build that sets it stops with an error. A file
built outside the OS build sees `C3OS_VERSION` `"0.0.0"`. Because `make` also takes variables from the
environment, a `VERSION` variable set in your shell is used too.

### The number and its limits

The number is `major << 20 | minor << 10 | patch`, so comparing numbers compares versions. Each part is 0 to
1023, and `0.0.0` is refused (0 means "no version" on the disk). `tools/c3version.py` checks and converts the
text; the build stops when it is not a version.

### Where the version appears

| Place | File |
|---|---|
| boot message | `kernel/main.c` |
| `/proc/version` | `fs/proc.c` |
| the `uname` system call | `proc/syscall.c` |
| the `uname` command and the shell's welcome line | `shell/cmd_sys.c`, `shell/shell.c` |
| lock and session screen, boot screen | `gui/session.c`, `gui/splash.c` |
| Settings, About (read from `/proc/version`) | `rust/c3apps/src/apps/prefs/about.rs` |
| Settings, Software Update on a system without slots | `rust/c3apps/src/apps/prefs_update.rs`, `rust/pkgcore/src/update.rs` |
| SSH identification string | `net/sshd.c`, `net/ssh_app.c` |
| version of the apps that are part of the system, as package dependencies see it | `kernel/pkg.c` |
| the kernel started by kexec, on the amd64 PC | `soc/qemu-pc/kexec.c` |

### Updates

- `system.upd` carries the number in its signed header, with the readable name `c3os-X.Y.Z`
  ([updates.md](../system/updates.md#version-numbers)). `tools/c3update.py image --version` also takes a plain integer.
- An update is refused when its version is lower than that of the running system, or when the version is equal
  and its [build number](../system/updates.md#build-numbers) is lower.
  Only a build with `UPDATE_DEV=1` can override this, with `update apply --allow-downgrade`.
- No lowest version is stored: after a rollback to an older slot, the reference is the older version again.
- The version is written as `X.Y.Z` by the loader, the `update` command and its sentences, the host tools and
  the Software Update page.

### Plain numbers below 1024

Builds from before `X.Y.Z` numbered their images 1, 2, 3 and so on. All of those order below `0.1.0` (which is
1024), and a number below 1024 is still written as it is. Two consequences:

- **A `0.0.Z` build** has a number below 1024, so the places that format the number (update messages, the loader,
  `c3update.py info`, the Software Update page) show just `Z`. `C3OS_VERSION` and the image name keep `0.0.Z`.
- **An installed system from before `X.Y.Z`** takes a new image and shows its name (`meoos-0.1.0`) correctly, but
  some of its messages write the raw number: "Version 1024 is installed ...".

File names of built images (`c3os.bin`, `system.upd`, the PC image) carry no version.

### Other version numbers

These are independent of the MeoOS release and stay so:

- **System apps that are updated on their own** have their own `MAJOR.MINOR.PATCH` in
  `rust/c3apps/updatable.conf`; a copy runs only when it is newer ([app-kernel-split.md](../system/app-kernel-split.md)).
- **Packages** have their own version ([packages.md](../packages/packages.md)). `pkg_parse_version` in
  `sdk/kernel/pkg_format.c` compares them part by part; each part is 0 to 1023, the same limit as above.
  `tools/sysapp.py` uses the same encoding.
- **File formats and internal structures** have format numbers of their own.
