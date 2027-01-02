# The check before a push, and CI

Two things keep `main` buildable: `make check` on the computer of whoever pushes, and GitHub Actions on the pull
request. CI runs the same `make check`, so a failure is found before the push, not after it.

## `make check`

```sh
make check
```

| Step | What it catches |
|---|---|
| `git diff --check` against `origin/main` | trailing white space and conflict markers you add (not in `third_party/`) |
| `cargo fmt --check` on the crates of `FMT_CRATES` (`tools/check.mk`) | a formatted crate that is no longer formatted; the other crates are not checked yet |
| `make abi-check` | a header of the kernel interface changed without a look at `C3_ABI_VERSION` ([build.md](build.md#kernel-changes)) |
| compile every C and assembly object | errors and warnings in the kernel, driver modules, app libraries and C test programs |
| `cargo check` on every app | type errors in Rust |

It checks amd64 with every test switch on (`TEST_IMAGE=1`), links nothing and builds into `build-check/`. `make`
and cargo redo only what changed: the first run takes about a minute on four cores, a run with nothing changed a
few seconds. It needs what an amd64 build needs ([amd64-qemu.md](../platforms/amd64-qemu.md#build-and-run)) and `rustfmt`.

It does not link, does not run anything, and does not compile ARM64. For a change under `arch/arm64/` or
`soc/qemu-virt/`, run `make check CHECK_SOC=qemu-virt CHECK_BUILD=build-check-arm64` as well. `CHECK_BASE=<commit>`
compares with another base than `origin/main`.

To have git run it before every push, copy the hook into your clone. It is shared by all its worktrees, and no git
setting is changed:

```sh
cp tools/githooks/pre-push "$(git rev-parse --git-path hooks)/pre-push"
```

`git push --no-verify` skips it once.

## What CI runs

| Workflow | When | What |
|---|---|---|
| `.github/workflows/ci.yml` | every pull request | `make check`; the host tests in Python; the amd64 test image; in QEMU `tools/installed-boot-test.py` (an installed disk starts) and the cases `01_boot`, `03_files` and `14_lifecycle`. A change to documentation alone is only checked for white space |
| `.github/workflows/full.yml` | a tag `v*`, or by hand (Actions, "full", "Run workflow") | `tools/test-round.py --pc` (amd64) and `tools/test-round.py --all` (ARM64) ([testing.md](testing.md#a-test-round)) |

A new push to a pull request cancels the run of the previous one. When a run fails, its logs are kept for seven
days as an artifact of the run; a full run also prints the end of each failed log in the job's own log.

Not in the pull request run: `tools/proc-test.py` (one of its cases measures time and fails under emulation),
`tools/pc-boot-test.py`, and `make -C tests/host` (some of its programs do not build on Linux yet).

**Cost.** The workflows use GitHub's standard runners only, which are free for a public repository.

**Security.** Pull requests come from strangers. The workflows have a read-only token and no secrets, never use
`pull_request_target`, and pin every action to a commit.

## Cache

A push to `main` that changes more than documentation runs `make check` and builds the test image, without booting
it, and saves a cache. Pull requests restore the newest one and never save, so that one pull request cannot change
what another starts from.

| Saved | What it saves the next run |
|---|---|
| ccache | compiling C files that did not change |
| `~/.cargo/registry` and `build-check/check-rust` | fetching and checking dependencies |
| the programs of `main` (`build-apps/`) | building any program: a pull request that changes nothing they are made of builds the kernel alone, with `APPS_FROM=` ([build.md](build.md#kernel-changes)), which refuses them otherwise |

Measured on four cores: `make check` 60 s without the cache and 31 s with it; the test image of a change to the
kernel alone 117 s and 21 s. A change to a program or a library for programs still builds all programs. The key of
the cache holds the Rust version and the scripts of `tools/ci/`, so a change to either starts afresh.

## The build machine

`tools/ci/setup.sh` prepares an Ubuntu x86-64 machine: QEMU, the Rust targets, the `sdk` and `senfs` submodules and the
cross toolchains. Ubuntu has no `x86_64-elf` or `aarch64-elf` compiler to install, so
`tools/ci/elf-toolchain.sh` makes one out of the Linux GCC of the same architecture, without the headers of its C
library. Builds for a release are not made with it.

The Rust version is pinned in the two workflows (`RUSTUP_TOOLCHAIN`): raise it there.

The runners may or may not have `/dev/kvm`. The pull request run uses it when it is there and QEMU's emulation
otherwise.
