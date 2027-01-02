# Contributing to MeoOS

Thank you for looking. MeoOS began as a project for learning and fun, and it is now aiming to be a system you can
really use ([use at your own risk](README.md#use-at-your-own-risk), [roadmap](docs/project/roadmap.md)). It aims to be
complete, light, compact, stable and fast, and **those five come before new features**: a change that makes the
system heavier or less predictable needs a good reason, however useful the feature.

## Ways to help

- Try it in QEMU ([docs/development/build.md](docs/development/build.md)) and report what breaks.
- Improve the docs: a wrong statement, a missing step, something that was hard to understand.
- Pick a finding from [docs/project/code-audit.md](docs/project/code-audit.md); each lists the files and a proposed fix.
- Test on a configuration nobody has tried, and say what happened.
- Add support for another Intel GPU ([docs/graphics/adding-an-intel-gpu.md](docs/graphics/adding-an-intel-gpu.md)).

## Reporting a bug

Open an issue with:

- **Version:** the commit (`git rev-parse --short HEAD`) and branch.
- **Machine:** the exact `make` or QEMU command line, the host system and the QEMU version.
- **Steps:** the shortest sequence that shows the problem, what you expected, what happened.
- **Serial log:** the console output from boot to the problem, as text. Include any `*** EXCEPTION` lines
  and the output of `cat /proc/reset` after a restart ([docs/system/reliability.md](docs/system/reliability.md)).
- A screenshot for anything on the desktop.

Search existing issues first; add to one rather than open a duplicate.

## Reporting a security problem

Open a public issue, like any other bug. Say what is affected, how to reproduce it and what an attacker
gains; leave out real passwords, keys and personal data. The known limits are listed in
[docs/security/security.md](docs/security/security.md). See also [SECURITY.md](SECURITY.md).

## Before you write a larger change

Open an issue and describe it first when the change:

- adds a feature, a dependency or a directory;
- moves, renames or reformats files;
- changes an interface in `include/`, the HAL, a driver interface, the window API or an on-disk format;
- removes code.

These collide with work in progress, and a short discussion saves you from writing something that cannot be
taken. Small fixes need no discussion.

## Technical rules

The full rules are in [docs/development/coding-style.md](docs/development/coding-style.md). The ones that decide whether a change
can be taken:

- **Languages:** the kernel, the drivers and the display server are C. Apps are Rust. No new C apps.
- **English only:** code, comments, docs, commit messages, text on screen.
- **Dependencies** are avoided by default. An external crate or C/C++ library needs a stated reason, a pinned
  version, a size figure and an entry in the third-party notes
  ([section 4](docs/development/coding-style.md#4-rust-style)).
- **Docs in the same change:** what you change in behaviour, you change in the doc that describes it
  ([table](docs/development/coding-style.md#9-what-each-change-must-document)). Anything not built is marked **Planned**.
  Whoever changes behaviour, an interface or a structure updates the matching page **and its diagram** before
  asking for a merge. `python3 tools/docmap.py main` warns about changed folders whose page did not change
  ([which page](docs/development/coding-style.md#which-page-describes-which-source)); it warns only, since a pure refactoring
  needs no new text. `python3 tools/docmap.py --check` checks the table itself against the tree.
- **Checked before every push:** `make check` passes. It type checks what changed, in seconds after its first
  run, and CI runs the same command ([docs/development/ci.md](docs/development/ci.md), with an optional pre-push hook).
- **Builds clean:** `make SOC=qemu-virt BUILD=build-<name>` from a clean directory with no new warning.
- **Tested in QEMU:** it boots to the login prompt and the thing you changed works. Say in the change what
  you ran and what you could not test ([docs/development/build.md](docs/development/build.md#check-a-change)).
- **No personal data or secrets** in files: no names, e-mail addresses, private network addresses, keys.
- **No licence headers** in source files for now (see "Licence" below).

## Check rights before adding anything

The project is published as open source, so check before you add a new file format, codec, protocol, library,
font, icon, picture, data table, copied code or product name:

- **Licence:** what it is, and whether it fits AGPL-3.0-or-later, also MIT for code that the App SDK publishes and
  LGPL-2.1-or-later for code in `senfs/` ([docs/project/licensing.md](docs/project/licensing.md)).
- **Patents:** any known patents that cover it.
- **Trademarks:** whether a name or mark belongs to someone else.

Record the source and licence in the [third-party notes](docs/project/third-party-notes.md). If the answer is unclear,
ask before it is merged. Do not imitate another product's logos, icons or distinctive look.

## Commits

- **Commit rarely.** Work uncommitted until a part is finished and works, then make one commit with its tests
  and docs. A feature is usually 1 to 3 commits. 10 is the hard limit, not a target.
- **Build and test once per branch,** on its last commit, before handing it over, not after each commit. If
  something fails, fix it and run again only what failed.
- **Signed.** Every commit carries a verified signature, yours.
- **One subject per commit:** one logical change.
- **Message and branch name:** as described below.
- **No attribution lines:** no `Co-Authored-By`, no "generated by" or tool lines, no links to chat sessions.
  If a tool helped you write a change, you are still its author and answer for every line.
- No file-mode noise and no build output (`git diff --summary` shows mode changes).

### Commit messages

The subject follows [Conventional Commits](https://www.conventionalcommits.org/): `type(scope): summary`.

| Type | For |
|---|---|
| `feat` | a new feature or behaviour |
| `fix` | a bug fix |
| `docs` | documentation only |
| `refactor` | restructuring that changes no behaviour |
| `perf` | a speed, memory or size improvement |
| `test` | tests only |
| `build` | the build system, toolchain or dependencies |
| `ci` | continuous integration |
| `chore` | upkeep that fits no other type |
| `revert` | undoing an earlier commit |

- The **scope** is optional and names the part that changes: `usb`, `files`, `senfs`, ...
- The **summary** is imperative and lower case (names keep their capitals), with no full stop. Keep the whole
  subject within about 72 characters.
- The **body** says why, when that is not obvious.
- A **breaking change** to the ABI or a file format has `!` before the colon and a `BREAKING CHANGE:` footer
  that says what breaks.
- Merge commits keep Git's default subject.

```
fix(usb): stop polling a device that was unplugged

feat(senfs)!: store times in nanoseconds

BREAKING CHANGE: volumes written by older versions must be formatted again.
```

The rule applies to new commits; existing history is not rewritten.

### Branches and tags

- The main branch is `main`.
- Work happens on short-lived branches named `type/short-name`, with the commit types above, in lower case with
  hyphens: `feat/chat-ui`, `fix/usb-unplug`, `docs/install`.
- One topic per branch. Start it from the newest `main`, merge it through a pull request and delete it after the
  merge.
- Releases are tags such as `v0.1.3`; see [docs/project/releases.md](docs/project/releases.md).
- In the public repository the only working branch pushed is `main`.

## Versions and releases

How releases are numbered, branched and tagged, and what a fix release may contain:
[docs/project/releases.md](docs/project/releases.md).

The version number changes only when the project owner creates a tag and a release. Test builds keep it and are
told apart by their build number, made from the date, which `make` sets by itself
([docs/system/updates.md](docs/system/updates.md#build-numbers)). Do not raise `VERSION` in a pull request.

## Pull requests

Pull requests from outside the project are welcome.

- **You stay the author.** Your commits keep your name in the history, and a merge preserves that
  authorship. Use the name and e-mail address you want to be public.
- **You must have the right to submit what you send:** it is your own work, or you are allowed to pass it
  on. Do not send code copied from a project whose terms you have not checked.
- **You agree to the contribution terms** in "Licence" below, by keeping this line in the pull request
  description: `I agree to the contribution terms in CONTRIBUTING.md.` Without it a pull request is not merged.

The flow:

1. Fork the repository and create a branch from `main`, named as in [Branches and tags](#branches-and-tags).
2. Make one change with one subject. Split unrelated fixes into separate pull requests.
3. Follow the commit rules above: signed commits, no co-author or tool attribution lines.
4. Build from a clean directory with no new warning, boot it in QEMU and try what you changed.
5. Rebase onto the newest `main`, run `make check`, push and open the pull request against it. CI runs on it
   ([docs/development/ci.md](docs/development/ci.md)).
6. In the description say: what changes and why; how you checked it (commands, what you saw); what you could
   not test; any cost in image size, memory or boot time; the issue it answers, if any.

## How a change is reviewed

**Every pull request needs the approval of the maintainer, [@tuanvu0995](https://github.com/tuanvu0995), and
only the maintainer merges.** Reviews and comments from others are welcome, but they do not replace that
approval.

A change is read against the rules above, built from a clean directory and booted in QEMU. Review asks:
does it do one thing, does it keep the system light and stable, are the docs true afterwards, could it break
a branch in progress? Expect questions and requests for a smaller change. Silence is not approval.

## Licence

Copyright (C) 2026 Pixalab Team.

MeoOS is under the GNU AGPL version 3 or later ([LICENSE](LICENSE)). What apps link or copy is under the MIT licence
in the [App SDK](https://github.com/tuanvu0995/meoos-sdk). The SenFS
library in `senfs/` is under the GNU LGPL, version 2.1 or later ([senfs/LICENSE](https://github.com/tuanvu0995/senfs/blob/main/LICENSE)). It is a git
submodule: send a change to its files to <https://github.com/tuanvu0995/senfs>. The App SDK in `sdk/` is a submodule
too: send a change to its files to <https://github.com/tuanvu0995/meoos-sdk>.
[docs/project/licensing.md](docs/project/licensing.md) says which file is under which. Third-party code keeps its own notices
([NOTICE.md](NOTICE.md), [docs/project/third-party-notes.md](docs/project/third-party-notes.md)).

**Contribution terms.** When you send a contribution:

- You keep the copyright in it, and your name stays on your commits.
- You license it to everyone under the licence of the files it changes; a new file takes the licence that
  docs/project/licensing.md gives for its folder.
- If it changes or adds a file that docs/project/licensing.md lists as not in the SDK yet, you license
  that contribution to everyone under the MIT licence as well (SPDX `MIT`), so that it can move to the SDK and
  no user of the SDK is bound by the AGPL through it.
- You also give Pixalab Team and the maintainer, [@tuanvu0995](https://github.com/tuanvu0995), a perpetual,
  worldwide, non-exclusive, royalty-free and irrevocable right to use, change and distribute it, and to license it to
  others under other terms, including commercial ones. This lets the project change its licence later without
  asking every contributor. Versions already published stay available under the licence they came with.
- You confirm that you have the right to give these permissions, for example that your employer does not own
  the work.

Do not add licence headers or licence files of your own.

## Working inside the project

This section is for people and agents with their own branch in the main repository.

- `main` is the integration branch; it always builds and boots. Each piece of work has its own branch in its own
  git worktree (`git worktree add ../c3os-worktrees/<name> -b <type>/<name> main`).
- Work, build (`BUILD=build-<name>`) and run QEMU (own `SSH_PORT`, `HTTP_PORT`) only inside your worktree.
  The stash is shared by all worktrees: name your entry and apply it by its hash, never with a bare
  `git stash pop`.
- Before a merge: rebase onto the newest `main`, clean build, boot check, docs check. The branch is merged
  through a pull request, with a merge commit that names it, and then deleted.
- Never rewrite history that is on `main`; fix it with a follow-up commit.
- Third-party code in `third_party/` is vendored: do not edit it by hand. What was changed in it is written in
  its `README.c3os`, and a script in the folder makes those changes again.
