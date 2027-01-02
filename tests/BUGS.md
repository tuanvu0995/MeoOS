# Known bugs found by the test suite

Bugs the automated tests found that are **not fixed on this branch**, because they belong to another area, plus
a short list of what was found and fixed. A test that checks an open bug carries `known_bug = "<ID>"`: its
failure is printed as `known` and does not fail the run; when the bug is fixed the run says
`FIXED: remove known_bug <ID>`, and the entry here and the mark in the test are removed together.

How to read an entry: steps to reproduce on a fresh disk as `root`, what should happen, what happens, where
the evidence is, and the file the cause is suspected in. "Evidence" names the test; run it with
`C3_KEEP=1 tests/run.sh <test name>` to get its console log and screenshots in `tests/out/`.

Status words: **reproduced** (seen in a run of the test), **by reading the code** (not yet seen in a run).

## Files (file manager)

### FILES-1: OK and Cancel of the name prompt are outside the window

- **Steps:** `explorer /root &`, click **New folder**.
- **Expected:** the prompt's text field, OK and Cancel are all inside the window.
- **Actual:** the text field takes the whole row and pushes OK and Cancel past the right edge; they cannot be
  clicked. Enter still confirms.
- **Evidence:** `05_apps.test_files_prompt_buttons_are_reachable` (reproduced; the failure message gives the
  x positions).
- **Suspected:** `rust/c3apps/src/apps/explorer.rs`, the prompt row: a `text_input` with no width before the
  buttons (`rust/c3apps/src/ui.rs` gives a text input the rest of the row).

### FILES-2: typing in the name prompt does not replace the suggested name

- **Steps:** `explorer /root &`, click **New folder**, type `typed` without pressing anything else.
- **Expected:** the suggested name is selected, so typing replaces it: the field shows `typed`.
- **Actual:** the typed letters are inserted into the suggested name.
- **Evidence:** `05_apps.test_files_typing_replaces_the_default_name` (reproduced).
- **Suspected:** `rust/c3apps/src/apps/explorer.rs`: the prompt does not select its initial text when it opens.

## Display server

### GUI-2: `win_create` lets an app in the background take the keyboard focus (by reading the code)

- **Steps:** have an app without the focus open a window while you type in another one.
- **Expected:** the keyboard stays with the window being typed in.
- **Actual:** the new window is put on top and gets the focus, so what is typed next goes to it. It does not
  while a trusted window (a permission or password prompt) has the focus, or with `WIN_F_NO_FOCUS`, which the
  caller chooses. `win_raise` refuses a caller without the focus, so it does not add to this, but it does not
  close it. **Not fixed.**
- **Evidence:** none; no test.
- **Suspected:** `gui/compositor.c`, `win_create_ex` (`take_focus`). A fix needs the display server to know
  whether the user asked for the new window.

## Networking

### NET-1: killing a task inside a network call can stop the network (by reading the code)

- **Steps:** start a task in a tight fetch loop (`sh -c "while true; do wget http://10.0.2.2:<port>/ -O /dev/null; done" &`),
  kill it after a fraction of a second, repeat some dozens of times, then fetch a page or ping.
- **Expected:** the network keeps answering and the heap returns to where it was.
- **Actual:** the network stops answering (`wget` never returns). By the code: lwIP's glue uses plain semaphores for the core lock,
  semaphores and mailboxes. A kill is postponed only while a task holds an `rmutex` or is inside the VFS
  (`task_nokill_enter`); a task killed while it holds the lwIP core lock leaves it taken for ever, and one
  killed while it waits in a blocking connect or write leaves the stack with a pointer to a message on its
  freed stack.
- **Evidence:** `11_network.test_kill_during_network_calls` (reproduced with 6 rounds; not every run: one full run passed it).
- **Suspected:** `net/sys_arch.c` (the lock and mailbox functions should count as no-kill sections, like
  `rmutex_lock`), and the blocking calls in `net/net_syscalls.c`.

## Sandbox

### SBX-2: `permd` is still in the list of essential names (by reading the code)

- **What:** `permd`, which shows the permission question, is started on demand and must not be essential: root
  has to be able to end a hung one. It runs that way today
  (`08_protect.test_permd_started_on_demand_is_protected` passes), but `permd` is still in `essential_names`
  (`kernel/sched.c`). The entry does nothing on the on-demand path; a `permd` line in `/etc/inittab`, or a call
  of `task_mark_essential()` on it, would still make it unkillable.
- **Fix:** remove it from the list, from the comment above it and from the list in `docs/kernel/overview.md`.

## PC (amd64)

### AMD-1: no reset reason and no crash record after a reset

- **Steps:** `ARCH=amd64`: run `kpanic now`, wait for the login prompt, read the boot log and `/proc/reset`.
- **Expected:** `reset reason: software reset` and the record of the fault, as on arm64.
- **Actual:** the machine resets itself, but the boot reports `power-on` and no record.
- **Evidence:** `09_reliability.test_kernel_fault_is_reported_once_after_the_reset` (reproduced).
- **Suspected:** `soc/qemu-pc/platform.c`, `platform_reset_reason()` always answers power-on; and
  `soc/qemu-pc/link.ld` puts `.noinit` below `_bss_end`, inside the range the Multiboot loader clears.

## Kernel limits worth knowing

These are limits, not defects, but tests ran into them and a user will too.

### KERNEL-2: the kernel uses 118 MB whatever the machine has

- **What:** the heap ends at the linker script's `LENGTH = 118M` (`soc/qemu-virt/link.ld`), so
  `/proc/meminfo` shows about 112 MB with QEMU at 2 GB. The rest of the RAM is never used.
  `06_memory.test_idle_memory_against_baseline` prints both figures.

### BUILD-1: `make` does not link again when a source file was removed

- **Steps:** build, delete a `.c` file that is picked up by wildcard (as happened with `apps/sysmon.c`), build
  again.
- **Actual:** the old `c3os.elf`, still containing the removed code, is kept: the list of objects changed but
  no remaining prerequisite is newer than the image. Remove `<build>/c3os.elf` once after such a change.
- **Suspected:** `Makefile`: the link rule does not depend on the list of objects itself.

## Text that is not English

Checked with a search for Vietnamese letters in sources and docs: the only hits are test data that must stay
(`gui/app_gtest.c` draws Vietnamese text to check the font's glyphs; `rust/c3apps/src/textmodel.rs` and
`tools/test_clipboard.c` use it for text-handling tests). No interface text, comment or doc is in another
language.

## Open after the merge round of 2026-12-27

No test carries a `known_bug` mark for these yet, so each still fails the run.

| Test | What happens | Owning part |
|---|---|---|
| `12_sched.test_busy_task_above_the_shells_priority` (SCHED-1), PC, 1 core | a task that never yields at priority 3 (`kpanic spin`) keeps the shell (2) from running: no echo of a key within 5 s. The same at `4505ed61`, 2 of 2 runs. It was listed as fixed here by mistake | scheduler |
| `tools/proc-test.py`, `locktest turn` and `locktest low` (PC, 4 cores on a server) | 56 small reads beside a loop that syncs where 1000 are wanted (longest 133 ms); the low-priority reader's longest read 200.4 ms against 200. The disk's slow sync is the likely reason, not proven | file system lock (`fs/vfs.c`) |
| `35_capture` on amd64, 5 of 6 (all pass on ARM64) | amd64 records no video, so the control bar is 424 px wide; the test clicks and compares for the 588 px bar. Not a crash, and nothing is taken without being asked for | Capture's test |
| `42_long_paths` on amd64, 4 of 5 (all pass on ARM64; the same before the round) | characters of very long command lines are lost on the serial console | amd64 serial console input |
| `41_previews` where the host has no `ffmpeg` | the first test, which starts the machine, is skipped, so the other five fail | the test |
| `13_settings.test_full_table_changed_right_before_reboot` (PC), rare | `/etc/settings.conf.new` is left behind after a reboot that follows a change at once; the settings themselves are right. 2 of 42 runs at `4e8663a4`, 0 of 40 on the tree before that round; the cause is unknown | `kernel/settings.c` or the file system (not known) |

## Found by the suite and fixed

Kept short; the commit messages and the tests have the details.

| What was wrong | Test | Where it was fixed |
|---|---|---|
| Force-closing a hung app left its task running | `04_gui.test_force_closed_app_does_not_keep_running` | on the base |
| A `while` loop that ended normally left status 1 (the status of its condition); so did an `if` without a branch that ran | `02_shell.test_loop_exit_status`, `test_if_exit_status` | `shell/sh_interp.c` |
| A redirection that could not write everything (full disk) left status 0 | `21_shell_write_errors` | `shell/sh_interp.c` |
| A toast on screen showed a notification that arrived under Do Not Disturb | `16_notifications.test_do_not_disturb_also_covers_a_toast_already_on_screen` | `gui/notify.c`, by the owner of notifications |
| `permd`, started on demand, ran as the user of the asking app, who could end it in the middle of a question | `08_protect.test_permd_started_on_demand_is_protected` | by the owner of the sandbox |
| `kpanic now` did not fault on amd64: its "illegal instruction" was a valid one there | `09_reliability.test_kernel_fault_is_reported_once_after_the_reset` | `apps/syslogd.c` |
| A power cut during a settings save left `/etc/settings.conf.new` behind for good | `10_power.test_system_is_whole_after_the_power_cuts` | `kernel/settings.c` |
| A task killed in the middle of a file operation kept the filesystem lock: the whole machine froze (`ps` never answered; System Settings killed while opening froze it at once) | `07_stability.test_kill_during_file_operations`, `test_kill_app_while_it_starts`, `test_kill_while_holding_another_kernel_lock` | `kernel/sched.c`, `kernel/ksync.c`, `fs/vfs.c` |
| A killed `app &` leaked 2976 bytes | `06_memory.test_open_close_many_times` | `shell/sh_interp.c` |
| `kill <pid of gui>` and `service stop gui` ended the display server; any app could end any user's task | `08_protect` | `kernel/sched.c` |
| Ended tasks stayed in the list ("Ending" in Task Manager) while any task kept the CPU busy | `07_stability.test_ended_tasks_are_collected_while_the_cpu_is_busy` | `kernel/init.c` |
| A command that finished in an unlucky instant was reported as failed | seen as `wininfo failed with status 1` | `kernel/app.c` |
| The crash record of a kernel fault was never reported; the boot log claimed a watchdog was armed | `09_reliability` | `soc/qemu-virt/platform.c`, `soc/qemu-virt/link.ld`, `kernel/watchdog.c` |
| The power menu and `reboot` did not write pending settings; a save in progress could be cut by the shutdown | `10_power` | `kernel/power.c`, `kernel/settings.c` |
| Task Manager kept its own list of protected names: it offered End task for essential tasks missing from it, and refused it for any program with a listed name | `tools/test_taskmodel.rs`, `08_protect` | `rust/c3apps/src/taskmodel.rs` (the kernel's `ESSENTIAL` flag) |
| A click in a dialog also reached the widget under it; a close request made a responsive app look hung | `05_apps.test_files_rename_and_delete`, `test_task_manager_lists_and_ends_tasks`, `04_gui.test_close_button_asks_a_responsive_app_every_time` | fixed by their owners in `rust/c3apps/src/ui.rs` and `gui/compositor.c` |
| Esc during the boot did not show the kernel log with a USB keyboard on amd64 (0.1.4): the driver was a module there and started only with the display server, just before that looks for Esc | `tools/pc-boot-test.py`, "after Esc the desktop waits for a key" | the USB keyboard driver is part of the kernel again (`Makefile`), and the input drivers start right after the modules are loaded (`kernel/init.c`, `drivers/input.c`) |
