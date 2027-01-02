# MeoOS App SDK

Make an app for MeoOS without touching the OS source: create it from a template, build it, run it in a virtual
machine, look at it, click and type into it, read what it prints. One command does all of it: `meoapp`.

The SDK is made for people **and for AI agents**: `meoapp` never asks a question, every command can answer in
JSON, every error says how to fix it, and an agent can see and operate its own app without a human.

| Page | Content |
|---|---|
| this page | setup, quick start, the files of an app, limits |
| [meoapp.md](meoapp.md) | every command, working with a running app, JSON answers, exit codes |
| [package-conf.md](package-conf.md) | the app manifest: every key and its rule |
| [permissions.md](permissions.md) | what an app may ask for, and how it is enforced |
| [sdk-tutorial.md](sdk-tutorial.md) | your first app, step by step |
| [sdk-api.md](sdk-api.md) | the `meosdk` crate: everything an app can call |
| [sdk-design.md](sdk-design.md) | why it is built this way, what is planned |
| [apps.md](../apps/apps.md), [syscall-design.md](../kernel/syscall-design.md), [sandbox-design.md](../security/sandbox-design.md) | the system underneath: the app model, programs and system calls, permissions |

Names: the operating system is MeoOS. Identifiers that already exist in the code keep the older name `c3os`
(`C3_APPDATA`, the `c3os` ELF note, `sdk/rust/meokit`).

## What is in the SDK

```
sdk/meoapp            the command
sdk/meoapplib/        its code (Python 3, standard library only)
sdk/meosdk/           the Rust crate apps depend on
sdk/templates/        minimal, widgets, files: complete small apps, also the examples to read
sdk/selftest.py       test of the SDK itself: runs every template in QEMU
```

**Where it lives.** `sdk/` is a git submodule: the App SDK's own repository,
<https://github.com/tuanvu0995/meoos-sdk>, under the MIT licence. MeoOS builds from it, and **an app of your own needs only
that repository**. The project `meoapp new` creates is yours, under the licence you choose
([licensing.md](../project/licensing.md#the-app-sdk-sdk)). A change to the SDK is made there.

## Setup (macOS, Homebrew)

```sh
brew install qemu aarch64-elf-gcc
rustup target add aarch64-unknown-none-softfloat      # rustup from https://rustup.rs
export PATH="$PATH:<the MeoOS source tree>/sdk"       # so that `meoapp` is found
meoapp doctor                                          # checks all of the above and prints a fix per problem
```

The first `meoapp build` or `meoapp run` builds the OS once (a few minutes) into `build-sdk/` in the SDK root
(set `MEOAPP_BUILD` to use another directory). After that a build takes seconds.

## Quick start

```sh
meoapp new my-app            # creates ./my-app from the template "minimal"
cd my-app
meoapp run                   # builds, starts MeoOS in QEMU without a window, installs and starts the app
meoapp screenshot -o shot.png
meoapp click 232 225         # the "Click me" button
meoapp log                   # what the app printed: "clicked 1 times"
meoapp stop                  # always stop the virtual machine when you are done
```

Edit `src/main.rs`, then `meoapp run` again: it replaces the running session. Every command is described in
[meoapp.md](meoapp.md).

## For a PC (amd64)

Every command takes `--arch amd64` (or set `MEOAPP_ARCH=amd64`). The default is `arm64`.

```sh
brew install x86_64-elf-gcc
rustup target add x86_64-unknown-none
meoapp package --arch amd64    # target/<id>.c3pkg for a PC
meoapp run --arch amd64        # the same app on an emulated PC, to try it
```

`build` and `package` make only the C library for apps, into `build-sdk-amd64/`. `run` builds the whole OS
once, which also needs `rustup target add x86_64-unknown-linux-musl`.

The package is signed with a TEST key of `build-sdk-amd64/`. A system installs it (`pkg install <file>`, as
root) only if it was built with that key: build the image for the computer with `BUILD=build-sdk-amd64`.

`meoapp` itself does not run on MeoOS yet (**Planned**).

## An app's files

```
my-app/
  package.conf          the manifest: id, name, version, permissions
  Cargo.toml            the package name must be the id; depends on meosdk through .sdk/sdk/meosdk
  rust-toolchain.toml
  src/main.rs           the app
  icon.png              the icon, a PNG strip (docs/packages/packages.md, "Icons")
  README.md             how to run the app; the project is yours, with no licence file
  files/                optional: read-only resources, installed next to the program
  AGENTS.md             instructions for an AI working on this app
  .sdk                  a link to the SDK root, created by meoapp on every build (not committed)
```

The keys of the manifest are in [package-conf.md](package-conf.md), the permissions it can declare in
[permissions.md](permissions.md).

**Opening a file of the user's needs no permission.** Call `meokit::chooser::choose_open` right after a click or key
press: the system's dialog asks, and the app gets the chosen file alone, read-only. **In a sandboxed app
`Choice::path()` is empty**: use `Choice::name()` and `Choice::file()`
([sandbox-design.md](../security/sandbox-design.md#a-file-the-user-picks)).

## Following the system's theme

The user switches between dark and light, and picks an accent color, while apps run. Every window is woken at
once (the event `WIN_EV_THEME`, [gui.md](../graphics/gui.md)) and widgets follow by themselves. An app that draws with `gfx` takes its colors from `ui::theme` in every frame and keeps none from an
earlier one; `theme::is_dark()` and `theme::accent()` answer where the tokens do not cover a case
([sdk-api.md](sdk-api.md), "theme").

## Limits today

- `run` starts QEMU only, not a real computer. One screen size, 800x600. The virtual machine has a network card with QEMU's
  user-mode network (outgoing connections work; no port of the guest is reachable from the host).
- Every `run` is a cold boot (about 3 to 5 seconds); installing into a running system is planned with the
  on-device agent ([sdk-design.md](sdk-design.md) section 5).
- `meoapp run` installs the program directly, unsigned. `meoapp package` makes a signed package, which the
  system installs with `pkg install <file>` ([packages.md](../packages/packages.md)); a system installs only packages signed
  with a key it was built with. There is no `meoapp` command for installing a package into a session.
- No threads, timers or sound in the API yet, and file modification times are not stable yet ([sdk-api.md](sdk-api.md), "Planned").
- A permission prompt is a window of the system ("Permission", with Allow and Don't Allow): take a screenshot
  to find it; `meoapp click` can answer it today. On a system with the
  on-device agent, injected input will not reach such prompts.
- `meoapp shell` runs as the user `dev`, not as root; there is no per-app log.

## Testing the SDK itself

```sh
python3 sdk/selftest.py      # creates, builds and runs every template in QEMU, then checks the failure paths
python3 tools/meoapp-console-test.py    # the tool reads the guest console while it types on it
```
