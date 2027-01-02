# Testing: the automated suite, the soak test, adding tests and architectures

MeoOS is tested by booting it in QEMU and using it the way a person would: typing on the serial console,
moving the pointer and pressing keys through QEMU's control channel, and looking at the screen. Code:
`tests/` (Python, standard library only) and the test hooks in `gui/test_hooks.c`.

What is and is not verified is stated per file below. Parts marked **not yet run** have never been executed and may need corrections the first time they are. The
rounds of the repeated tests were reduced in the last full runs (see "Settings" below); the soak test has not
been run.

Logic that needs no hardware is also tested on the build machine, without QEMU: `make -C tests/host`
(`tests/host/`). That includes the display interface and the Intel display driver and its register dump against a mock, and the boot screen's hand-over to the driver
([intel-gpu-design.md](../graphics/intel-gpu-design.md#9-risks-and-what-stays-untested-until-hardware));
`make -C tests/host check-kernel` compiles the driver files that no platform builds yet, and needs both cross
compilers.

`tests/host/test_fsync_dir.c` runs the VFS and the SenFS driver on disks in memory, with a stand-in CPU in
`tests/host/vfsstub/`, and checks what a power cut after `fsync` of a folder would leave.

`tests/host/test_utimens.c` runs the same pair with the driver's two time calls replaced by ones that note what
they were given: who may set which time, "now", "omit" and the events. `tests/host/test_senfs_times.c` checks what
SenFS then puts on the disk.

Dynamic x86-64 glibc programs, built by another toolchain, are run on amd64 by `tools/glibc-test.py` (not part of
the suite: the binaries it runs are not in the repository; its header says which).

## A test round

A merge round builds **one image** and runs every test on it:

    tools/test-round.py             # ARM64: build into build-test, then all tests
    tools/test-round.py --list      # which steps the changes since `--since` call for
    tools/test-round.py --all       # every step, changed or not

`make TEST_IMAGE=1` is that image: `TEST=1 TESTS=1 SANDBOX_DEMO=1 AUDIO=1 SYSAPP_TEST=1` at once. Every test
switch is a compile-time one, so a build made without them holds none of the hooks; there is no switch to set at
boot. The tools that build an image of their own when run by hand (`proc-test.py`, `net-test.py`,
`sandbox-qemu-test.py` and the like) take the round's image instead, named by `C3_TEST_IMAGE`.

- **Every round:** the case files of the suite (one machine each), processes, sandbox, network, SSH, services,
  HTTPS, injected input, drag and drop, sound, USB, and the tests that need no QEMU.
- **Only when their area changed** since `--since` (default `HEAD`, the current branch, so only uncommitted changes; name the branch you started from to count commits): writable mappings, helpers,
  restricted processes, TCP window scaling, the e1000e driver, SSH from the Terminal, system app updates, and the
  A/B update tests. The paths of each are in `tools/test-round.py`.
- At most three machines run at once. The process and sound tests measure time and run alone.
- A step that passed leaves no log. Failed steps leave theirs, and `times.txt` says how long every step took, in
  `<build dir>/test-round/`.

The update tests are the one exception to "one image": they need images with other version numbers and one that
cannot boot, which they build themselves in folders of their own.

**What a round does not cover:** a build without test switches, without sound, or for the PC is not even compiled,
so a mistake that only shows there is found later (at a release, or when a PC image is made). The image under test
also has test programs that a release does not, which can move memory figures.

## Short rounds: the core set

The full suite takes long, so a merge round on amd64 runs only the core set and the cases of the parts it changed:

| Area | Run |
|---|---|
| Boot and sign-in | `01_boot` |
| Files | `03_files` |
| Processes | `14_lifecycle`, `tools/proc-test.py` |
| UEFI boot | `tools/pc-boot-test.py`, once per round |

- The full suite runs once, on the commit that becomes a PC update.
- A case that passed is not run again without a change. A failed case is run once more.
- A round that changes only applications is built, not tested.
- ARM64 is compiled or tested only when `arch/arm64/` needs it.

## On demand: the emulated PC

The PC (amd64) is not part of a round. It is checked when a kernel or image is made for a real machine, before its
safety audit and before a new USB stick is written:

    tools/test-round.py --pc        # the suite, processes, USB, the PC boot path and kexec, on QEMU q35

It builds a test image, a `pc-image` and two kexec kernels with a key it generates, so it needs about five times
the disk space of an ARM64 round, and it is emulated on an ARM computer: allow an hour. Where QEMU's UEFI
firmware is not found, set `OVMF_CODE` and `OVMF_VARS`.

That run proves the sources. The stick that will be written is checked too, from the very folder it is written
from, with the key it was built for:

    SSH_KEY=<private key> tools/pc-boot-test.py <build dir of the image>

## Before a release

The tested image is not the released one, so the release build is checked by itself (how releases are numbered:
[releases.md](../project/releases.md)):

    make BUILD=build-release AUDIO=1 SSHD=0 PKG_PUBKEY=<hex> UPDATE_PUBKEY=<file>
    tools/release-check.py build-release

It fails if the build holds a test command, test program or test switch, trusts a TEST key for packages or system
updates; on ARM64 it then boots the build, signs in, types and clicks, and checks that
the test commands are unknown. A PC release is built with `SOC=qemu-pc` and booted with `tools/pc-boot-test.py`.

## Running the suite

    tests/run.sh                    # everything: clean-checkout build check, test image build, all tests
    tests/run.sh shell files        # only tests whose name contains "shell" or "files"
    tests/run.sh 07_stability.test_kill
    tests/run.sh -l                 # list the tests

**Choosing tests by name also runs the tests that prepare them.** The tests of one file share a machine and its
disk, and a later test may check files or settings that an earlier one created. So for each file with a match, the
runner starts at the file's first test and stops after the last match: `tests/run.sh persistence_across_reboot` runs
`03_files` from the top up to that test. A `note` line says how many tests were added, `-l` marks them, and they
count like any other test (a failure among them fails the run). Choosing a test late in a file can therefore take
much longer than the test itself.

It needs `qemu-system-aarch64`, the cross compiler and Rust target of a normal build ([build.md](build.md))
and `python3`. It opens no network port: the console and QEMU's control channel are unix sockets in a private
temporary directory, and every run uses its own disk image, so several runs can work side by side.

`tests/run.sh` does three things:

1. **Clean-checkout build.** `HEAD` is checked out into a temporary directory and built. This catches files
   that exist only in a working tree. (Uncommitted changes are tested by the steps below, not by this one; a
   note says so.)
2. **Test image.** `make BUILD=build-test TEST=1 TESTS=1 SANDBOX_DEMO=1`. `TEST=1` adds the test hooks (next
   section), the program `chello` (`user/tests/chello.c`) and `gtest inj` (`INPUT_INJECT_TEST`). `TESTS=1` adds
   the test commands, the test programs of `user/tests/` and the test apps such as `sample`
   ([app-layout.md](app-layout.md)), which some tests use. It is a separate build directory on purpose: a normal
   build contains none of this, and `tools/release-check.py` refuses a build that does.
3. **Tests.** `tests/run.py` runs `tests/cases/*.py` in name order.

Output is one line per test:

    ok    02_shell.test_pipes_and_redirects                      0.2s
    known 02_shell.test_loop_exit_status                         0.0s  SHELL-1 (tests/BUGS.md)
    skip  08_protect.test_setter_is_for_root_only                0.0s  needs the test hooks of a TEST=1 build
    FAIL  04_gui.test_close_button                               6.1s  timed out after 6 s waiting for ...

The summary names every skipped test again with its reason, so that a check that did not run is seen.

| Word | Meaning | Fails the run |
|---|---|---|
| `ok` | passed. With `FIXED: remove known_bug ...` the test carries a known-bug mark that is no longer needed | no |
| `known` | failed, and the test is marked with a bug listed in [`tests/BUGS.md`](../../tests/BUGS.md) | no |
| `skip` | cannot run here (for example: needs the hooks, and the image is a normal build) | no |
| `FAIL` | failed, or ran into its time limit (a time limit is a `FAIL` even for a known bug: it may be a hang) | yes |

The exit status is 0 only when nothing failed, 1 when a test failed, 2 when no test matched.

When a test fails, `tests/out/<time>-<pid>/<file>/` keeps `<test>.fail.txt` (the message and the last console
output), `<test>.fail.png` (the screen), the whole console log and the disk image. If the system had stopped
answering, the text also says where the CPU was, with function names:

    CPU samples (program counter <- return address):
      0x402353ac trap_entry start.S:150 <- 0x402062e4 sem_wait_timeout sched.c:280   [interrupts off]
    interrupts were off in every sample: the timer cannot run, so no task is ever woken

After a failure the runner closes stray windows, or boots the system again on the same disk if it is stuck,
so later tests of the file still mean something.

The runner keeps as little as it can, to spare the disk. A test file that passed leaves nothing. A file with a
failure leaves its `*.fail.txt` files, one screenshot and the last 64 KiB of each log; its disk images are removed.
When everything passes, the output directory is removed. `C3_KEEP=1` keeps everything.

### Settings

All optional, as environment variables.

| Variable | Default | Meaning |
|---|---|---|
| `ARCH` | `arm64` | architecture: `tests/arch/$ARCH.py` holds everything specific to it |
| `BUILD` | from the arch file (`build-test`) | build directory of the test image |
| `C3_KERNEL` | `<BUILD>/<image name>` | kernel image to test, e.g. a normal build of another branch |
| `C3_SMP` | from the arch file (`2` on arm64, `1` on amd64) | processor cores of the guest. The tools in `tools/` use `QEMU_SMP`, also 2 by default |
| `C3_MEM` | from the arch file (`2G`) | guest RAM; 2 GB is the smallest machine MeoOS supports |
| `C3_QEMU` | from the arch file | QEMU binary |
| `C3_QEMU_EXTRA` | | more QEMU arguments, e.g. `-vnc :47` to watch a run |
| `C3_DISK`, `C3_DISK_MB` | a new 64 MB image per test file | disk image to use, or the size of a new one |
| `C3_SOCKDIR` | a new temporary directory | where the console and control sockets are created |
| `C3_OUT` | `tests/out/<time>-<pid>` | logs, screenshots, disk images |
| `C3_KEEP` | | `1`: keep all output (disk images, whole logs, passing files) |
| `C3_TIMEOUT_SCALE` | `1` | multiplies every test's time limit (a loaded or slow computer) |
| `C3_SKIP_FRESH`, `C3_SKIP_BUILD` | | `1`: skip step 1, step 2 |
| `JOBS` | number of processors | `make -j` |

Test runs use four cores: set `C3_SMP=4` for the runner and `QEMU_SMP=4` for the tools. Runs on one or two cores
are not required. (The machine's minimum stays two cores.)

Tests that repeat something take their count from a variable, so a quick run and a thorough run are the same
test: `C3_LEAK_ROUNDS` (200), `C3_KILL_FS_ROUNDS` (40), `C3_KILL_START_ROUNDS` (60), `C3_KILL_START_APPS`,
`C3_POWERCUT_ROUNDS` (8), `C3_POWERCUT_SEED`, `C3_NET_KILL_ROUNDS` (40), `C3_SCHED_BOUND_MS`
(100), `C3_UPDATE_BASELINE`. Each is described at the top of its test file.

A normal build can be tested too: `C3_KERNEL=build-arm64/c3os.elf python3 tests/run.py 07_ 08_`. Tests that
need a hook are then skipped.

## What the suite covers

| File | Tests | Covers | State |
|---|---|---|---|
| `01_boot.py` | 8 | boot messages, first-boot format, login, services, version, memory figures, display, second boot keeps the disk | run, pass |
| `02_shell.py` | 14 | echo and status, pipes, redirects, variables, arithmetic, control flow, exit status of loops and `if`, scripts, system commands, background tasks and kill, a faulting task, the read-only image, long lines, memory after many commands | run, pass; the status checks are **not yet run** |
| `03_files.py` | 12 | create/read/delete, directories, copy/move, truncation, errors, a larger file with checksum, many small files, `df`, permissions of a normal user, persistence over reboot and power cycle, deleted files stay deleted | run, pass |
| `04_gui.py` | 24 | pointer, the bar's memory figure, an idle display server, start menu, window drawing, drag, minimize, maximize, focus, keyboard and shifted keys, clipboard, close button, a responsive app is never force-closed, a hung app can be, killed app's window, the C window API, window churn, many windows, more apps than windows, quick controls and power menu, restart from the menu | run, pass |
| `05_apps.py` | 14 | Counter, Hello, Files (browse, open, new folder/file, rename, delete), Editor (type, save, open, unsaved-changes dialog), Task Manager (list, end a task), System Settings (every pane opens), window menus, memory after closing | run, pass (2 known: FILES-1, FILES-2) |
| `06_memory.py` | 4 | idle memory against `tests/baseline/memory-<ARCH>.json` (+5 % fails), memory of each app while open and after closing (0 bytes), foreground/pipeline/background/faulting commands leak nothing, open and close 200 times in three ways | run, pass |
| `07_stability.py` | 4 | kill during file operations, kill of apps while they start (System Settings included), kill while holding another kernel lock, ended tasks are collected while the CPU is busy | run, pass |
| `08_protect.py` | 13 | essential tasks cannot be ended: `kill`, odd arguments, `task_kill()` with any number, `service`, a normal user, the `ESSENTIAL` column, a task with a protected name, `task_set_essential` and its privilege check, Task Manager | run, pass (1 known: SBX-1) |
| `09_reliability.py` | 6 | reset reason, no crash on a clean boot, the watchdog line, a task fault, `crash_note`, a kernel fault is reported once after the reset, a power cycle reports none | run, pass (1 known on amd64: AMD-1) |
| `10_power.py` | 7 | `poweroff`, `reboot` and Shut down keep files and a setting changed a moment before; power-off while settings are being saved; two shutdown requests at once; power cuts during writes; the system is whole afterwards | run, pass |
| `11_network.py` | 3 | tasks killed inside network calls leave the network working | run, pass (1 known: NET-1) |
| `13_settings.py` | 5 | settings keys of 43 characters, refusal of 44, a full table of 64 long entries over a reboot, a full table changed right before a reboot | skipped: needs the 43-character key limit, so **not yet run** |
| `14_lifecycle.py` | 12 | logging out, restarting and shutting down ask the apps first: unsaved text and Cancel, Save lets it go on, a new file saved with the file chooser, a hung app and "... anyway", log out, locking while waiting, a second choice, the System Settings button, the panel over a resize edge, a loose program's name, the bounded wait of a console `poweroff` | run, pass |
| `14_settings_app.py` | 10 | System Settings: change a password (mismatch, empty, login with it after a restart), add a user (duplicates and bad names), root not listed, set date and time (impossible values), the computer name, time zone over a restart | run, pass; skipped without the restyled System Settings |
| `15_terminal.py` | 11 | the Terminal app: typing, line editing, Ctrl+C (also to the foreground group, with `TEST_IMAGE=1`), much output, exit, Ctrl+D, close button, four at once | run, pass |
| `16_notifications.py` | 9 | toast, history panel, Clear all, rate limit, mute, Do Not Disturb, long text | run, pass |
| `24_notify_actions.py` | 13 | notifications with actions: buttons, click on the body, stack and queue, Do Not Disturb, mute, lock screen, the ordinary toast next to them | run, pass |
| `26_alarm_alerts.py` | 4 | alert alarms on the desktop: the Stop and Snooze buttons, a click on the card, sign-out and sign-in while one rings | run, pass |
| `18_redraw.py` | 4 | partial redraw leaves nothing stale: clicks, typing over a selection, changing pages, moving a window | run, pass |
| `19_permissions.py` | 6 | an ordinary user cannot read secrets, change system files, administer the machine or become root with a wrong password; own files work | run, pass |
| `20_diskfull.py` | 5 | a full data partition: clean write errors, `passwd` and `useradd` leave the accounts whole, restart, space comes back | run, pass |
| `21_http_firewall.py` | 7 | the web server against bad paths, bad requests and slow clients; firewall rules and limit; only root manages them | run, pass |
| `22_raw_packets.py` | 5 | hostile Ethernet frames sent by the test as the only peer: broken headers, fragments, floods, random data | run, pass (about 3 minutes) |
| `12_sched.py` | 3 | console and pointer response with busy tasks at and above the shell's priority, per core count | run, pass |
| `40_core_limit.py` | 5 | every core up to the kernel's limit is online, the log line about cores left out, `/proc/cpuinfo` and `/proc/cpus` complete, `smptest`, Task Manager with all cores, power-off; `C3_SMP` sets the machine | run, pass on 4 cores (ARM64); with 34 on the PC the "parallel" figure of `smptest` is only reported on a smaller host ([smp.md](../kernel/smp.md#the-core-limit)) |
| `41_photos.py` | 3 | Photos: the shared chooser from a start without a file, "Set as wallpaper", pictures opened from Files and from the desktop; screenshots in both themes | run, pass |
| `46_desktop_drag.py` | 9 | drag and drop on the desktop: icons onto folders, Trash and free places, files from and to Files, Ctrl, Escape, a taken name, hover opening, pins that follow, the lock screen during a drag; screenshots in both themes | run, pass (ARM64) |
| `47_desktop_underbar.py` | 1 | the desktop's window covers the whole screen; icons, menus and the pointer keep below the top bar; screenshots in both themes | run, pass (ARM64) |
| `41_previews.py` | 5 | Files: thumbnails and the preview window, links that lead to a picture, nowhere, to a device and in a loop, Space in a typed name, a shutdown waiting for a paste, System Settings beside the picture helper; makes its media with ffmpeg on the host | run, pass (ARM64, 6 of 6) |
| `42_save_as.py` | 4 | Save as with formats: the ending follows the format and the format the ending, the returned path, format and quality, the Replace question names the final file | run, pass (ARM64) |
| `23_single_instance.py` | 5 | one instance per app: a second start raises and restores, two quick starts, an app started from a shell, a second file over unsaved text, Terminal and Files twice | run, pass |
| `23_single_instance.py` | 7 | one instance per app: a second start raises and restores, two quick starts, an app started from a shell, a second file over unsaved text, Terminal and Files twice, launches before the first window, a starting instance that is killed | run, pass |
| `23_single_instance.py` | 9 | one instance per app: a second start raises and restores, two quick starts, an app started from a shell; Terminal, Files and Editor twice; a file already shown raises its window; an argument for a running and for a starting instance; a relative path; a starting instance that is killed (the lost argument is reported) | run, pass |
| `24_bar_groups.py` | 7 | one cell per app: the marks, the window list (open, close, choose, restore, keys), the lock screen, back to one window; saves pictures of the list, dark and light | run, pass |
| `34_privacy_signs.py` | 6 | the privacy signs: order and place, the popup and that it follows, the hold time, the row that opens Settings, the lock screen; saves pictures, dark and light | run, pass |
| `32_file_chooser.py` | 7 | the file chooser over Editor as an ordinary user: open, save new, replace, cancel, a killed chooser, the asking window closed, moved and taking no input | run, pass |
| `32_prompt_order.py` | 3 | a trusted prompt stays on top and keeps the keyboard: a window with a question, a question over the prompt, minimizing; needs `gtest inj`, which `TEST=1` builds (`INPUT_INJECT_TEST`) | run, pass |
| `33_danger_dialogs.py` | 2 | Delete and Empty Trash: Enter never presses the red button, Space presses what has the ring | run, pass |
| `34_links.py` | 3 | symbolic links planted on the disk (needs a host C compiler for the `senfs` tool): reported as links, not opened or followed, copied, renamed and removed as themselves | run, pass |
| `35_links_root.py` | 10 | work done as root over planted links leaves the target alone: home folders, `chown -R`, app data and package removal, the account, switch, permission and settings files, logs, services, login items, vault removal, the Trash | run, pass |
| `36_links_follow.py` | 4 | the system calls over planted links (`openat2` among them), an installed app judged at the target, a race of swapped names against opens, and a held folder moved into a closed place (`user/tests/linktest.c`; where the kernel is built elsewhere, copy `user/apps/linktest.elf` too) | run, pass |
| `37_links_start.py` | 4 | programs started through a link: the app and data folder of an app and of a helper, the mark of installed code, a dynamic linker (needs `user/apps/linktest.elf` and `pietest.elf`) | run, pass |
| `39_big_write.py` | 2 | 220 MB written, synced and read back the same after a restart, also with 192 MB of RAM; no commit fails | run, pass |
| `12_sched.py` | 3 | console and pointer response with busy tasks at and above the shell's priority, per core count | run, pass (1 known: SCHED-1) |
| `37_screen_buffers.py` | 3 | screen-sized buffers are pages and not kernel heap, three maximized windows, the desktop on virtio-gpu; at another screen size: `GUI_W=1920 GUI_H=1080 BUILD=build-1080 tests/run.sh screen_buffers` | run, pass |
| `21_shell_write_errors.py` | 3 | a redirection, `cp` and `tee` that fill a small disk end with a status other than 0; a pipe closed by its reader does not | **not yet run** |
| `24_file_structs.py` | 2 | the file system's structs are declared once in Rust; `ssh-keygen` over an existing key file | run, pass |
| `23_shell_input.py` | 5 | a program reading `< file` byte for byte, also in front of a pipeline, Ctrl-C while it reads, the keyboard without a redirection, the status of 300 pipelines | run, pass |
| `24_shell_suggest.py` | 13 | colours of the typed line, the grey suggestion and the keys that take it, Tab for paths, commands and options, hostile file names, plain output where colours are off, the Terminal app | run, pass |
| `41_sharing.py` | 9 | `C3_sbx_confine` from inside a process, and that the kernel gets its memory back; sharing from Files and System Settings; folders that are refused (nested, outside the home) or gone; the server from the host computer (read-only, read and write, wrong passwords, stop from the top bar); uses host port 56500 (`C3_SHARE_PORT`) | run, pass |
| `46_calendar.py` | 5 | Calendar: hover and pressed fills of days, events and calendar rows; `.ics` files dropped on the window are imported after a question; updates by `UID`, a cancellation, a new event filled from a file | run, pass |
| `48_contacts.py` | 5 | Contacts: the empty window, a new contact, import, search, the Edit menu by mouse, the questions before changes are dropped or a contact deleted, the row menu, export | run, pass (amd64, 5 of 5) |
| `48_contacts_handoff.py` | 9 | Contacts and the hand-off: a card to add, several cards, `open`, unsaved changes, a second item while a question is open, a card with no contact, Write email (button and row menu) to a stand-in for Mail, no mail app, a long and a bad address; `C3_SHOTS=<folder>` saves pictures; needs `sample`, so an image built with `TESTS=1` or `TEST_IMAGE=1` (the build of `tests/run.sh` has neither: build first, run with `C3_SKIP_BUILD=1`; the case says so when `sample` is missing) | run, pass (amd64, 9 of 9) |
| `53_gpu_mappings.py` | 1 | the composer's layer buffer keeps its pages whatever a program does with its mapping: `MADV_DONTNEED` is refused; `munmap`, `fork()` and exit free nothing of it; no GPU is needed | run, pass (ARM64) |
| `49_calculator.py` | 8 | Calculator: the empty bill, lines and the total, the typed line's value, a line that cannot be added, Clear all and Undo, Copy, Copy total and Paste, Export CSV, a long bill that scrolls, the menus; `C3_SHOTS=<folder>` saves pictures | run, pass (amd64) |
| `53_gpu_mappings.py` | 1 | the composer's layer buffer keeps its pages whatever a program does with its mapping: `MADV_DONTNEED` is refused; `munmap`, `fork()` and exit free nothing of it; no GPU is needed | run, pass (ARM64) |

Other areas have their own tools, which the
suite does not call yet: `tools/update-test.py` (A/B updates), `tools/net-test.py` (network, needs Internet
access and fixed ports), `tools/sandbox-qemu-test.sh`. A test round runs them ([A test round](#a-test-round)).
`tools/usb-fat-test.py <MODULES build>` (a FAT32 stick and a driver installed from it,
[filesystem.md](../system/filesystem.md#fat32-volumes)) is run by hand when that code changes.

## The test hooks

`make TEST=1` defines `C3OS_TEST`, which compiles `gui/test_hooks.c` and a few lines in the display server and
the heap; it also defines `INPUT_INJECT_TEST` (`gtest inj`, [gui.md](../graphics/gui.md#injected-input-and-trusted-windows)). A normal build compiles them to nothing. The hooks are shell commands:

| Command | Prints |
|---|---|
| `wininfo` | screen size, bar height, pointer position, the logo, quick controls and notification bell cells of the bar, the open popup (and, with the quick controls open, their power button), one line per window (id, owner, geometry, focus, minimized, maximized, centers of the three title bar buttons, title), one line per app cell in the bar (its oldest window, center, number of windows) |
| `uidump [ms]` | every piece of text drawn in the next `ms` milliseconds with its drawing task and position: a test finds a button, tab, list row or menu item by its label, not by coordinates |
| `winlaunch <line>...` | launches each argument with `win_launch`, back to back, and prints what it returned (the pid, or -1) |
| `heapdump` | every used heap block (owner, size, address, start of its content): compare two dumps to see what a leak is |
| `tkill <n>` | calls `task_kill(n)` with any number and prints the result |
| `tessential <pid> <0\|1>` | calls `task_set_essential` |
| `lockhold <ms>` | takes a kernel mutex of its own, holds it, releases it |
| `guihang` | opens a window and never reads its events again |
| `tnote <name> <reason>` | calls `crash_note` |

`uidump` reports what an app drew into its window, also while the window is minimized or covered. A test
that asks "is it visible" compares screenshots instead (`04_gui.test_minimize_and_restore`).

## Writing a test

A case file is a Python module in `tests/cases/`. Functions named `test_*` run in the order they are written
and get the machine as their argument. One machine with a fresh, empty disk is booted per file and shared by
its tests, logged in as `root`. A test may rely on the tests written above it in the same file, never on a later one
or on another file.

```python
"""What this file checks."""
from c3test import *


def test_hostname_prints_the_name(vm):
    check_eq(vm.out('hostname'), 'meoos\n', "output of hostname")


def test_counter_counts(vm):
    w = vm.launch('counter', 'Counter')         # start an app, wait for its window
    vm.click_text('+', w)                       # click a label inside that window
    check(vm.wait_text('1', w), "one click on + should show 1")
    vm.close_window(w)


test_counter_counts.timeout = 30                # seconds; default 60
```

The best file to copy for a test that only uses the shell is `tests/cases/08_protect.py`; for a GUI test,
`tests/cases/05_apps.py`.

| Call | Does |
|---|---|
| `vm.sh(cmd, timeout=15, ok=None)` | runs a shell command; returns `(status, output)`. `ok=True` fails the test on a non-zero status. A command ending in `&` is started in the background |
| `vm.out(cmd)` | output of a command that must succeed |
| `vm.send(text)`, `vm.expect(regex, timeout, mark=)`, `vm.mark()`, `vm.since(mark)` | raw console access |
| `vm.ps()`, `vm.tasks()`, `vm.heap()`, `vm.meminfo()` | task list, heap use |
| `vm.launch(cmd, title)`, `vm.window(title)`, `vm.wait_window`, `vm.wait_no_window`, `vm.close_window(w)` | windows |
| `vm.click(x, y)`, `vm.drag`, `vm.scroll`, `vm.move`, `vm.key('ctrl', 's')`, `vm.type('text')` | pointer and keyboard (US layout) |
| `vm.texts()`, `vm.find_text`, `vm.wait_text(label, w)`, `vm.click_text(label, w)` | text on screen |
| `vm.screendump(name)` | a screenshot as an `Image` (`px`, `crop_bytes`, `mean`, `colors`); with a name also saved as PNG |
| `vm.reboot()`, `vm.power_cycle()`, `vm.power_cut()`, `vm.wait_off()`, `vm.boot_again()` | restart, pull the plug, wait for a power-off |
| `vm.note(text)` | a line printed under the test's result (measurements) |
| `vm.need_hooks()` | skips the test on an image without the hooks |
| `check(cond, msg)`, `check_eq(got, want, what)`, `check_in(needle, hay, what)`, `wait_for(fn, timeout)` | assertions; `wait_for` polls instead of sleeping |

Rules that keep the suite trustworthy:

- **English** names, messages and output.
- A message says what was expected and what happened, so a failure can be understood without the code.
- Wait for a condition (`wait_for`, `wait_text`, `expect`), do not sleep for a guessed time.
- Find things by label (`click_text`), not by coordinates.
- A test leaves the machine as it found it (no stray windows or background tasks).
- A file that must start, stop or kill the machine itself sets `BOOT = False` and boots in its first test
  (`tests/cases/10_power.py`). `vm.extra_args` adds QEMU arguments for the next start.
- A test for a bug that will not be fixed on the same branch gets `test_x.known_bug = "AREA-N"` and an entry
  in `tests/BUGS.md` with steps, expected, actual, evidence and the suspected file.
- Anything that is repeated takes its count from an environment variable with a default that keeps the
  normal run short.
- No architecture-specific value in a case file: register names, QEMU machine and device arguments and
  addresses come from `vm.arch`.

## Memory checks

`06_memory.py` reads exact heap figures (`free -b`, `/proc/meminfo`). The heap is one allocator for the whole
system and every block has an owner, so "opening and closing an app 200 times changes the heap by 0 bytes" is
a meaningful check, not an approximation.

The idle figure after boot is compared with `tests/baseline/memory-<ARCH>.json`; 5 % more fails. After a
change that is meant to use more memory:

    C3_UPDATE_BASELINE=1 tests/run.sh idle_memory
    git add tests/baseline

and commit the new baseline with the change that caused it.

## Soak test

    tests/soak.py 30                # minutes; needs the test image (tests/run.sh builds it)

Each round opens and closes every app (alternating the close button and `kill`), writes, copies, reads and
deletes files, and runs commands, a pipeline, a background task and a faulting task. Every
`C3_SOAK_REBOOT_EVERY` rounds (10) the system is restarted and a file written before the restart is checked.
After each round the heap is measured and written to `<out>/soak.csv`
(`seconds,round,heap_bytes,heap_blocks,tasks`).

It ends with status 1 when a step runs into its time limit (the report then says where the CPU was), when the
heap stays more than `C3_SOAK_LEAK_LIMIT` bytes (65536) above its level after the first round since the last
restart, when a file reads back wrong, or when the disk is formatted again at a restart.

**Not yet run.** No soak numbers exist yet.

## Power-cut test

`10_power.test_power_cuts_during_writes` runs a loop in the guest that creates a file, replaces a file,
copies a 20 KB file, changes a setting and deletes an old file, and prints a marker after each pass. At a
random moment the test kills QEMU, boots again and checks: the disk was not formatted again; the files of
every pass whose marker was seen are complete; the file of the pass that was cut is missing, empty or
complete; the replaced file holds one whole version; the copy is missing, empty or identical;
`/etc/settings.conf` parses; a new write works. `C3_POWERCUT_ROUNDS=200 tests/run.sh power_cuts` is a real run;
the default of 8 only shows that the test works. What the system promises is in
[reliability.md](../system/reliability.md#power-loss).

Killing QEMU loses nothing QEMU had already written to the image file, so this checks the order of the
guest's writes, not the behaviour of a real disk's cache.

## Several disks

`tools/rootdisk-test.py <build dir>` boots QEMU with two disk images it makes itself, in both orders, and checks
which one the system runs from and that the other is byte for byte unchanged
([drivers.md](../drivers/overview.md#which-disk-is-the-root)). The loader cases need `make ... ab` in that directory. The
choice alone is tested on the host: `make -C tests/host`.

## Partition tables

`make -C tests/host` also runs the tests of `lib/gpt.c` (`tests/host/gpt_test.c`): damaged and foreign drives,
read errors, power cuts and random damage on drives in memory.

## Adding an architecture

Everything a test needs to know about an architecture is in `tests/arch/<name>.py`. To add one, copy
`tests/arch/arm64.py` and set:

| Name | Meaning |
|---|---|
| `SOC` | value of `make SOC=` |
| `BUILD` | default build directory of the test image |
| `KERNEL` | file name of the image inside the build directory, as QEMU loads it |
| `QEMU` | QEMU binary |
| `MEMORY` | guest RAM (the smallest supported machine) |
| `qemu_args(kernel, disk, memory)` | the machine: CPU, RAM, how the image is loaded, display, keyboard, pointer, disk. The console must be the first serial port. The harness adds the console, control channel and `-display none` |
| `NET_ARGS`, `HOST_ADDR` | a network card on QEMU's user network, and the address under which the guest reaches the computer running the tests |
| `smp_args(cores)` | arguments for several processor cores |
| `ADDR2LINE` | tool that turns addresses into function names for the hang report (optional) |
| `REGS`, `irqs_masked(status)` | patterns for the program counter, return address and status register in QEMU's `info registers`, and how to tell from the status register that interrupts are off |
| `HAS_WATCHDOG` | `True` if the machine has a hardware watchdog (default: none) |

`Vm` waits for the sign-in state by searching the output of the command for it, not by its start: a message of the
display server can be printed in front of that output.

Then `ARCH=<name> tests/run.sh`. The tests assume only what MeoOS itself promises on every architecture: a
serial console with a login prompt, the shell, the 800x600 desktop, and a pointer with absolute coordinates.
If a new machine has no absolute pointer, `Vm.move` is the one place to adapt.

Idle memory differs per architecture: create `tests/baseline/memory-<name>.json` with `C3_UPDATE_BASELINE=1`.

**Planned:** `tests/arch/amd64.py` for the `qemu-pc` machine.

## Limits of the suite

- One QEMU machine at a time per run, without hardware acceleration by default: timing figures are those of
  an emulated CPU and depend on how busy the computer is. Tests that measure time say so in their output.
- The keyboard is typed as US layout, ASCII only.
- A known bug that makes the system hang shows as `FAIL` (time limit), not as `known`.
- The hooks are in the image under test: the tested image is not bit-for-bit the released one. Tests that
  need no hook can be run against a normal build (`C3_KERNEL`).

## Installing

The host tests cover the layout an installation writes, the loader's reading of a system slot and the warnings
(`tests/host/installwrite_test.c`, with a reinstallation cut off after every write; `diskreport_test.c`,
`diskseen_test.c`, `diskguard_test.c`).

`tests/host/diskmount_test.c` runs `kernel/disk_mount.c` against stand-ins: the volumes of a pulled disk, an idle one
and one still in use.

`tools/install-test.py <stick build> <system.upd>` (amd64) installs onto an NVMe disk in QEMU: a Windows disk is
named and stays byte-identical, nothing is written before Y or to a disk changed after the question, the installed
disk starts from slot A, and a reinstallation that is cut off never starts with the old data. Its header
says how the two builds are made. `tools/installed-boot-test.py` checks only that the firmware starts a disk the
writer made, and again with a damaged slot A; every pull request and the PC round run it. See [installer-design.md](../system/installer-design.md).
