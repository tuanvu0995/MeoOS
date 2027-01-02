# Starting a new kernel without the firmware (kexec)

For development on a PC: send a new kernel over SSH and run it in a few seconds, with the stick unchanged.
amd64 with a UEFI start only. **Built and tried in QEMU; not yet on a PC.**

## What it promises

- **A power cycle returns to the kernel on the stick.** Nothing is written to the EFI system partition's
  kernel, to firmware storage or to a firmware variable, and no firmware is called: boot services ended long
  ago.
- **Not over a GPU that may still use memory.** In a build with the render driver (`IGD_RENDER=1`,
  [intel-render-design.md](../graphics/intel-render-design.md#stopping-for-a-kexec-or-a-restart)) the driver stops the GPU on the way
  out, also while a program uses it; if it cannot, the machine restarts through the firmware instead. `kexec` is
  refused after an engine could not be reset, and, in a build without the display driver, while a program uses the
  GPU.
- **A bad file changes nothing.** The file is read and checked completely before anything is stopped.
- **Development builds only.** `KEXEC=1` builds it; only root may use it. A build without it has no command
  and no code (`KEXEC` is 0 by default). A release build that wants it would have to accept signed images only (the format of
  [updates.md](../system/updates.md)); that does not exist.

## The steps

    make SOC=qemu-pc KEXEC=1 SSH_KEY=<public key file> pc-image
    tools/kexec-send.py --approved <list> --key <private key> <host> build/c3os.bin

```mermaid
flowchart TD
    a["kexec &lt;file&gt; &lt;sha256&gt;"] --> b["read and check: header, sizes, boot_info version, SHA-256"]
    b -- bad --> x["refuse; the running system is untouched"]
    b -- good --> q["ask on the screen: Y on the machine's keyboard"]
    q -- "no" --> x
    q -- "Y" --> c["copy to a 2 MB aligned block below 4 GB, zero its .bss"]
    c --> d["flush settings and logs, unmount, close the disk"]
    d --> e["stop every device: the driver stop hooks"]
    e --> f["check: no PCI function of ours still masters the bus"]
    f --> g["mask the 8259 and the local APIC, interrupts off"]
    g --> h["trampoline: identity map, jump to start64(boot_info)"]
```

### The question on the screen

A network login is not enough to replace the running kernel. After the file has been checked, and before anything
is stopped, the running kernel shows the new kernel's version and SHA-256 (in groups of four) on the screen and
waits 60 seconds for **Y** on a keyboard attached to the machine (`confirm_ask()`, `include/confirm.h`). The SSH
command waits and says what happened:

- Y starts the new kernel. Any other key, no answer, no keyboard or no screen cancels, and the system carries on.
- The keys are taken from the keyboard drivers (`vinput_grab()`), so injected input, SSH and the serial console
  cannot answer. A key counts only once no key has been down for a second, so one held or queued before the
  question was up, or pressed while someone was still typing, does not; the screen says when it is ready.
- If the SSH connection drops, the question is cancelled and the screen and keyboard are given back.

On an unlocked desktop it is a dialog over the dimmed screen (`gui/confirm_dialog.c`); elsewhere, and if no
frame with the dialog appears within two seconds, the whole screen. Either way only the drawing differs. The
dialog has no buttons: the mouse cannot answer.

There is no switch that skips the question. It is one kernel function, so that a dialog of the desktop can take
over the drawing later.

With `-d` the file is removed as soon as it has been read, whether or not the kernel is then started:
`tools/kexec-send.py` uses it, so an upload does not stay on the disk.

### The kernel file

The file is `c3os.bin`, the same one a stick holds. It carries a small header at a fixed offset, filled by the
linker: magic `SENOSKX1`, the version of `struct boot_info` it understands, the bytes in the file, the bytes in
memory (with `.bss`) and the offset of `start64`. The SHA-256 is given on the command line by whoever sends the
file (`shasum -a 256` on the other computer); a truncated or damaged transfer is refused.

### What is handed over

`struct boot_info` (`arch/x86_64/bootinfo.h`), as the UEFI stage filled it, sealed with its magic number, version,
size and a checksum (a kernel that finds one of them wrong restarts the machine instead of believing the memory
map): the memory map **as the firmware
gave it** (the kernel keeps an untouched copy, because it splits its own to reserve the framebuffer and the log
area), the framebuffers, the ACPI pointer, the boot disk GUIDs and the log area. The new kernel may use every
byte of the old one.

The new kernel is entered as any loader enters it (`start.S`, `start64`): long mode, interrupts off, the image
and the loader's data identity mapped. The trampoline is a few position-independent instructions in one page
below 4 GB; its temporary page tables map the first 4 GB at 0 and in the direct map, so the instruction after
the switch of `CR3` still exists.

### Stopping the devices

No DMA may still run when the old memory is reused. A driver whose device needs more than losing bus mastering
registers a stop hook (`pci_set_stop()`, `include/pci.h`); the same hooks serve a power-off. With interrupts off,
`pci_stop_all()` (`drivers/pci.c`) goes over every function that has a hook or on which MeoOS switched bus mastering
on, runs the hook, turns the function's MSI off, switches bus mastering off and reads it back:

| Device | Its stop |
|---|---|
| xHCI | halt (`RS=0`, wait `HCHalted`), reset (`HCRST`), wait until ready |
| e1000e | interrupts masked, receive and transmit off, the PHY semaphore (`SWFLAG`) released, "GIO master disable" until no request is outstanding |
| virtio and others | nothing of their own |
| the screen | the display keeps scanning out the firmware framebuffer. A native display driver gives the plane back first (`display_restore_firmware()`) |

A message sent just before the devices stopped can still be waiting in the local APIC. The new kernel
acknowledges it and ignores it; a kernel from before MSI support does not, and its timer can then stay
blocked, so do not start such an older kernel this way.

A device that does not answer as expected **ends the jump**: the file systems are already unmounted, so the
machine restarts through the firmware instead.

### Several processors (later)

The other cores must not be left executing old code. Before the jump each is sent back to wait-for-SIPI with an
INIT IPI, which the new kernel's start-up expects anyway.

## The log

The log area in RAM ([pc-boot.md](../platforms/pc-boot.md)) is handed over, so the new kernel continues it instead of
starting a new one. It begins with the line `[kexec] ---- a new kernel starts ----`. The new kernel's USB
writer writes `KERNEL.LOG` from the oldest line the area holds, so the file has both kernels, as long as the
area (256 KB) does.

## What may be sent to a real machine

Agreed with the auditor:

1. Every change that alters the kernel binary is reviewed, as the difference from the last approved commit.
   Only documentation, tests and user programs are exempt.
2. A kernel is built from a clean commit only. `tools/kexec-send.py` sends a kernel only if its SHA-256 is in
   the auditor's list (`--approved`), which only the auditor writes.
3. Changes to the loader, the kexec code, the send tool, a Makefile or a linker script are always reviewed.

**Planned:** `tools/hw-inventory.py`, a list of what a kernel can do to hardware (port and MSR writes, PCI ids,
configuration writes, disk write callers), compared with the last audited one. It is a tripwire that points at
changes, not a gate.

## On an installed disk

`KEXEC=1` may be built into the owner's own installed system, never into a release.

| Rule | Held by |
|---|---|
| A kernel with `DISK_INTERNAL_GRANT` or `DISK_INTERNAL_ERASE` is never started this way | refused by the running kernel: it looks for the words such a build carries |
| No kexec while an update is on trial or waits for its restart | refused by the running kernel |
| The kernel that is started is built with `DISK_INTERNAL_ROOT=1` | whoever builds it: without it the data partition of the disk is read-only |

A kernel started this way was not loaded from a slot: both slots stay read-only until the next start by the
firmware, so it cannot apply updates. The rules above bind only a running kernel that has them.
`tools/installed-ssh-test.py` starts two kernels in a row on a system installed on NVMe.

## How it is checked

`tools/kexec-test.py`, in QEMU with OVMF, the stick image and the e1000e: sends a second build over SSH and
starts it, then checks that it runs, that SSH (with the same host key), the stick and an earlier file still
work, that a second kexec works, that both the USB controller and the network card were stopped, that
`KERNEL.LOG` has all the kernels, that a wrong SHA-256 and a cut-off file are refused with the system still
running, that the send tool refuses a kernel that is not on its list, and that the dummy internal disks are
unchanged. An image built with `KEXEC_TEST_STUCK=1` behaves as if a device would not stop, and the machine must
restart through the firmware. That a release build contains nothing of kexec is checked on the built file.
