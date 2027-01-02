# Code audit

Findings from reading the tree on branch `main` (December 2026, last checked at commit f5455bc): dead code,
duplication, unclear interfaces, layering violations, oversized files, build warnings and leftovers of the
ESP32 version. Nothing here has been changed in the code; each item is a proposal.

- **Severity**: *high* = can produce wrong behaviour or blocks other work; *medium* = costs maintenance time
  or misleads readers; *low* = tidiness.
- **Owner**: the area or branch that should make the change, so that it does not collide with work in flight.
- Items are ordered by value (benefit against risk and effort), best first.
- When an item is fixed, mark it **done** here in the same commit, with the commit that fixed it; done items
  are removed at the next full audit. Numbers are never reused.

## Summary

| # | Finding | Severity | Owner |
|---|---|---|---|
| 1 | ~~Crash record stores 64-bit addresses in 32-bit fields~~ **done** (a8a8f00, fe141ea) | | |
| 2 | ~~The package system is RISC-V only but still built into the ARM64 kernel~~ **done** | | |
| 3 | ~~`make all` and `make packages` fail on ARM64~~ **done** | | |
| 4 | One known Rust warning; C warnings **done** (a8a8f00); `-Werror` still open | low | `taskmgr`, build |
| 5 | ~~Test scripts in `tools/` target the removed ESP32 machine~~ **done** (removed) | | |
| 6 | ~~Three copies of the virtio-mmio register code~~ **done** on `amd64` (one transport-neutral layer) | | |
| 7 | Driver and command prototypes repeated in `.c` files | medium | drivers, `layout-renames` |
| 8 | ~~Every virtio interrupt goes to the network driver~~ **done** on `amd64` (`virtio_irq_request`) | | |
| 9 | ~~Dead ESP32 hardware API: GPIO, PWM, I2C, ADC, serial, LED~~ **done** (removed) | | |
| 10 | Unused kernel code: message queues, software timers, pty syscall face | low | kernel, `processes` |
| 11 | `extern "C"` outside the Rust binding modules | medium | apps (`terminal`, `notifications-settings`) |
| 12 | Layering: `gui/` includes `soc.h`, the shell reaches into a driver | medium | GUI, `packages`, drivers |
| 13 | Stale paths and words in comments and notices | low | each area, one sweep |
| 14 | Docs written for the ESP32 version: four **done**; two smaller leftovers | low | docs |
| 15 | ~~Licence statements contradict the open decision~~ **done**: GNU AGPL version 3 or later | | |
| 17 | Oversized files | low | GUI, shell, toolkit, `ssh` |
| 18 | Block device interface has the shape of NOR flash and 32-bit addresses | medium | storage |
| 19 | Fixed tables and limits spread over files | low | kernel, `processes` |
| 20 | Rust sources are not rustfmt-clean | low | apps, one sweep |
| 21 | `win_present_rect` ignores its rectangle | low | `compositor-perf` |
| 22 | On QEMU there is no watchdog device and no reset reason, so a crash record is never reported | medium | platform (`soc/qemu-virt`) |
| 23 | Example web routes that change state are built into the default image | medium | `layout-renames` / network |

## Findings

### 1. Crash record stores 64-bit addresses in 32-bit fields: done

Fixed in a8a8f00 and fe141ea: the four address fields are `uintptr_t` and `CRASH_MAGIC` was bumped. The
RISC-V field names `ra` and `tval` were then renamed to `link` and `addr` (same layout, same magic).

### 2. The package system is RISC-V only but still built into the ARM64 kernel: done

Removed together with everything that only served it. Installable apps are signed packages now
([packages.md](../packages/packages.md)).

### 3. `make all` and `make packages` fail on ARM64: done

`make packages` is gone and `make all` no longer needs it. The package rules are in `tools/c3pkg/c3pkg.mk`.

### 4. Known compiler warnings

The ten C warnings of a clean build were fixed in a8a8f00, and the last Rust one (an unread field in
`taskmgr`) is gone with the Task Manager restyle.

- **Then:** add `-Werror` for the project's own C files (not `third_party/`) so the build stays clean.
- **Owner:** whoever takes it; `-Werror` touches the top-level `Makefile` and must be announced to every branch.

### 5. Test scripts target the removed ESP32 machine: done

The scripts were removed, not ported. What they checked and nothing checks now is listed in
[security.md](../security/security.md) and [time.md](../system/time.md).

### 6. Three copies of the virtio-mmio register code

- **Where:** `drivers/virtio.c` + `virtio.h` (shared helpers, used by `vnet.c`, `vrng.c`); private copies of
  the register offsets, feature negotiation and queue setup in `drivers/vblk.c:6-25` and `drivers/vinput.c:6-18`.
- **Fix:** move `vblk.c` and `vinput.c` onto `virtio.c`. About 150 lines removed.
- **Done** on the `amd64` branch: `vblk.c`, `vinput.c`, `vnet.c` and `vrng.c` all use `drivers/virtio.h`; the
  register code exists once per transport in `drivers/bus/`.

### 7. Prototypes repeated in `.c` files instead of headers

- **Where:** `soc/qemu-virt/platform.c:62,120,133,140` (`vrng_read`, `vblk_init`, `vnet_start`, `cmd_rng`),
  `soc/qemu-virt/update_port.c:14` (`vblk_refused_writes`), `shell/cmd_rng.c:6` (`vrng_status`),
  `gui/compositor.c:353` (`platform_poweroff`), `shell/cmd_fs.c:649` (`cmd_vi`),
  `kernel/users.c:215`.
- **What:** the compiler cannot check that the declaration matches the definition; a signature change breaks
  silently. `platform_poweroff` is part of the platform contract but missing from `include/hal.h`.
- **Fix:** add `drivers/vblk.h`, `drivers/vrng.h`, `drivers/vnet.h`; declare
  `platform_poweroff` in `hal.h`; include them.
- **Owner:** drivers area; `layout-renames` if it is moving these files.

### 8. Every virtio interrupt goes to the network driver

- **Where:** `soc/qemu-virt/platform.c:27-28`: any IRQ in the virtio range calls `vnet_isr(irq)`.
- **What:** correct only while virtio-net is the single interrupt-driven device. A second one (block, input)
  would have its interrupts swallowed.
- **Fix:** a small IRQ table (`irq_register(irq, handler, arg)`) in the platform code.
- **Done** on the `amd64` branch for virtio: `virtio_irq_request(dev, handler, arg)` keeps a handler per
  device on both transports; PCI drivers use `pci_irq_request()`. A general `irq_register` for non-virtio,
  non-PCI devices on ARM64 does not exist yet.

### 9. Dead ESP32 hardware API: done

The declarations in `include/c3os.h` and `drivers/hw_stubs.c` were removed; no caller was left.

### 10. Unused kernel code

| Where | What | Fix |
|---|---|---|
| `kernel/ksync.c`, `include/ksync.h`: `kq_*`, `ktimer_*` | message queues and software timers that served the removed Wi-Fi driver; no caller in the tree | delete; keep `rmutex` |
| `kernel/pty_sys.c` | the pty system-call face, compiled against a "temporary shim" because `include/proc.h` does not exist on this branch; nothing calls it | keep out of the build until `processes` is merged, then delete the shim |
| `sdk/lib/printf.c:76` `sbuf_put_public` | a wrapper that exists only so `sdk/lib/string.c:165` can reach a static function through a function-local `extern` | declare the buffer writer in one internal header, or move `ksnprintf`'s helper next to it |

- **Owner:** kernel; `processes` for `pty_sys.c`.

### 11. `extern "C"` outside the Rust binding modules

- **Where:** `sdk/rust/meokit/src/ui.rs:42` (the `win_*` calls), `apps/prefs.rs:358` (`win_screen_size`),
  `apps/terminal.rs:114` (`win_create`, `win_wait`, `win_present_rect`, ... and its own copy of the event
  struct).
- **What:** the rule in `coding-style.md` keeps `unsafe` and C declarations in binding modules. Two
  independent declarations of `win_wait` with two `#[repr(C)]` event structs must both follow `win.h` by hand.
- **Fix:** a `win.rs` binding module with a safe `Window` type; `ui.rs` and `terminal.rs` use it.
- **Owner:** apps area; touches the Terminal app and the toolkit, so coordinate with `terminal-followup`.

### 12. Layering violations

| Where | Violation | Fix |
|---|---|---|
| `gui/compositor.c:7` includes `soc.h` | shared GUI code includes a machine header; it uses nothing from it | delete the include |
| `shell/cmd_rng.c` calls `vrng_status`; the command is registered from `soc/qemu-virt/platform.c` | a shell command reaches into one driver and is wired up by the machine | report device statistics through `platform_entropy` companions in `hal.h`, register `rng` in a shell table |
| `net/` holds `cmd_net.c` commands, `kernel/` holds `update` and `settings` commands | commands live with subsystems, not in `shell/` | acceptable; document as the rule (a command lives with its subsystem) rather than move |

- **Owner:** GUI, drivers, `packages`.

### 13. Stale paths and words

- **Old paths** from before the layout change: `sdk/include/win.h:1`, `sdk/include/uitheme.h:2`,
  `sdk/include/settings.h:8`, `sdk/include/gfx.h:4` (`rust/c3ui`), `rust/c3apps/src/lib.rs:2`,
  `rust/c3apps/src/apps/mod.rs:2`, `sdk/tools/genfont.py:2-3`, `NOTICE.md:10` all say `soc/qemu-virt/...` for
  files now in `gui/` and `kernel/`.
- **ESP32 vocabulary** ("flash", "board", "chip", "firmware", "machine mode") in comments of `include/hal.h`,
  `include/vfs.h`, `include/c3os.h`, `kernel/syslog.c`, `kernel/watchdog.c`, `fs/vfs.c`, and in `docs/apps/apps.md`.
- **Fix:** one mechanical commit per area; no behaviour change.
- **Owner:** any; best done right after `layout-renames` lands so paths are fixed once.

### 14. Docs written for the ESP32 version

- **Done:** `docs/system/reliability.md`, `docs/security/security.md`, `docs/apps/apps.md`, `docs/packages/packages.md` were rewritten
  against the ARM64 code.
- **Left:** `docs/development/porting.md` ("no MMU" in the assumptions although ARM64 enables one), `docs/system/time.md` (test
  instructions name the ESP32 test script). The security review itself still has to be re-run on ARM64 after
  finding 5.
- **Owner:** docs, with the area owner reviewing.

### 15. Licence statements: done

Decided: the system is under the GNU AGPL version 3 or later, SenFS is LGPL-2.1-or-later, and only the App SDK
repository offers what apps link or copy under the MIT licence ([licensing.md](licensing.md)). Left over, as
proposals that need coordination:

- **Public headers**: move the parts of `vfs.h`, `kernel.h`, `c3os.h`, `clock.h`, `users.h` and the other
  headers that `sdk/rust/meokit` mirrors into public headers that the SDK publishes, and separate them from the kernel
  headers (for example `include/public/`). Owner: toolkit and `layout-renames` areas.
- **Shared sources**: move the C files that are built for both the kernel and apps (`sdk/lib/string.c`,
  `sdk/gui/gfx.c`, `sdk/kernel/sandbox_core.c` and the others the SDK publishes) to one shared folder, so that this
  follows from the path. Owner: `layout-renames`.
- **SPDX identifiers**: one line per first-party file, in one announced commit, then a build check that every
  file has one and that no file the SDK publishes includes one that it does not. Owner: every branch (announce first).
- **Licence fields**: some system crates have no `license` field; those that have one say `AGPL-3.0-or-later`.

### 17. Oversized files

| File | Lines | Natural split |
|---|---|---|
| `sdk/rust/meokit/src/ui.rs` | 1764 | layout and frame state / basic widgets / list, table and text area / menus and dialogs |
| `shell/sh_interp.c` | 1219 | expansion and variables / parser / control flow / command execution |
| `gui/compositor.c` | 1114 | window management and API / top bar and popups / input / composition |
| `net/sshd.c` | 999 | transport and key exchange / channels and session |

- **What:** each is one translation unit with file-static state, so a split needs an internal header.
- **Fix:** split only when a file is being reworked anyway, in a commit with no other change.
- **Owner:** `compositor-perf` (compositor), `commands` (shell), apps (toolkit), `ssh` owner.

### 18. Block device interface is shaped like NOR flash

- **Where:** `include/hal.h` (`struct blockdev`: byte addresses as `uint32_t`, an `erase` call), `drivers/vblk.c`
  (emulates erase by writing `0xff`, caps the disk at 1 GB), `fs/vfs.c`.
- **What:** disks above 4 GB cannot be addressed, and every littlefs erase costs a full block write.
- **Fix:** block-number addressing with 64-bit counts; make `erase` optional.
- **Owner:** storage; affects `amd64`, `usb` (mass storage) and the update code. Interface change: needs
  agreement first.

### 19. Fixed limits spread over files

- **Where:** `MAX_TASKS` 24 (`include/kernel.h`), `MAX_FDS` 16 (`fs/vfs.c`), `MAX_WIN` 12 and `GUI_W/H`
  (`gui/compositor.c`), `VPATH_MAX` 128, heap sizes as `uint32_t`, RAM fixed at 118 MB in `link.ld` regardless of
  what the machine has.
- **Fix:** none needed now; the process model replaces most of them. Detecting the RAM size at boot is the
  one with immediate value.
- **Owner:** kernel, `processes`.

### 20. Rust sources are not rustfmt-clean

- **What:** files follow the 120-column style by hand; `cargo fmt` would touch most of them.
- **Fix:** add a `rustfmt.toml` (`max_width = 120`), format the whole crate in one commit when no app branch
  is in flight, then require it.
- **Owner:** apps; needs a quiet moment across all app branches.

### 21. `win_present_rect` ignores its rectangle

- **Where:** `gui/compositor.c:197`; documented as such in `sdk/include/win.h`.
- **Fix:** damage tracking in the display server.
- **Owner:** `compositor-perf`.

### 22. No watchdog device and no reset reason on QEMU

- **Where:** `soc/qemu-virt/platform.c:84-93`: `platform_watchdog_*` are empty and `platform_reset_reason`
  always answers power-on. `kernel/crashrec.c` ignores a crash record after a power-on.
- **What:** a hung system is never reset, the boot line `[wdt] hardware watchdog armed` is untrue, and the
  record saved by a kernel fault is never reported (checked with `kpanic now`: `/proc/reset` says
  `crash: none` after the reboot). `kpanic spin` also still announces "priority-9" although threads are
  capped at 3.
- **Fix:** report "software" after a PSCI reset (for example a flag in `.noinit` set by `platform_reboot`),
  so the record is read; print the watchdog line only when the platform has one; consider QEMU's watchdog
  device. Details in [reliability.md](../system/reliability.md).
- **Status:** reset reason, crash record and the watchdog line are done (a mark in `.noinit` set by
  `platform_reboot`; `.noinit` moved out of the loaded image; `platform_watchdog_present()`). Still open: a
  watchdog device for QEMU, and the "priority-9" text of `kpanic spin`.
- **Owner:** platform code; `amd64` needs the same answers: `platform_watchdog_present()` is a new HAL function
  every platform must provide.

### 23. Example web routes in the default image

- **Where:** `apps/sysmon.c`: the `sysmon` service with `/api/sysmon` and `/api/led`, started at every boot.
- **What:** an unauthenticated route that changes state on a GET ships by default
  ([security.md](../security/security.md), finding 2).
- **Fix:** remove the example service from the default build together with finding 9.
- **Status:** done. `apps/sysmon.c` was removed with both routes; the default image has no `HTTP_ROUTE()` left.

## Proposals that need coordination

These change files several branches touch, or change an interface. They should be scheduled, not slipped
into feature work:

| Proposal | Touches | Agree with |
|---|---|---|
| Remove or fence off the old package system (2, 3) | `Makefile`, `kernel/`, `net/`, `shell/sh_interp.c`, `kernel/init.c` | `packages` |
| Driver headers and an IRQ registration table (7, 8) | `drivers/`, `soc/qemu-virt/platform.c`, `include/hal.h` | `amd64`, `usb`, `wireless` |
| One virtio transport (6) | `drivers/v*.c` | `amd64` |
| Reset reason and watchdog on QEMU (22) | `soc/qemu-virt/platform.c`, `kernel/crashrec.c` | `amd64` |
| Block device interface (18) | `include/hal.h`, `fs/vfs.c`, drivers, update code | `amd64`, `usb`, `ab-updates` |
| `win.rs` binding module (11) | toolkit, Terminal, System Settings | app branches |
| `-Werror` after the warnings are fixed (4) | `Makefile` | every branch (announce first) |
| Whole-crate `cargo fmt` (20), stale-path sweep (13) | most files | every branch (do at a quiet point) |

## Not determined

- Unmerged branches were not audited; a finding may already be fixed there.
