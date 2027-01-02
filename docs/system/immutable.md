# Immutable system

The system is never modified while it runs; only user data is.

| Part | Where | Writable? |
|---|---|---|
| kernel, built-in commands, system apps, fonts, factory defaults, the packages of `/system/packages` | the kernel image (`build/c3os.elf`) | **no**: the MMU maps code and read-only data read-only (and writable memory non-executable, `PXN` and `UXN` on ARM64; only a process with the jit permission has pages that are both, [kernel/memory-and-exec.md](../kernel/memory-and-exec.md#who-may-run-what-it-generated)) |
| accounts, settings, user files, installed packages (`/data/apps`, [packages.md](../packages/packages.md)) | the data partition: a virtio-blk disk with SenFS (or littlefs with `FS=littlefs`, [filesystem.md](filesystem.md)), mounted at `/` | yes |

On an A/B disk (see [updates.md](updates.md)) the system image also lives on the disk, in two slots, and stays
immutable there too: the block driver refuses every write to the running slot and lets the filesystem write
only to the data partition.

What this gives:

* On an A/B system the system apps are read from the running slot when they are run, each page checked against a
  sum that the loader's signature check covers ([demand-loaded-system.md](demand-loaded-system.md)).
* A bug or a rogue app cannot patch the kernel or the system apps. Apps are user processes with page tables of
  their own and no access to kernel memory ([kernel/memory-and-exec.md](../kernel/memory-and-exec.md)). Kernel
  code is trusted, but cannot write the image by accident either: `rotest`, a kernel command, writes into the
  kernel's read-only data, the write faults (`EXCEPTION data abort ... (rotest)`) and only that task is stopped.
* Data cannot corrupt the system image. Wiping the data partition leaves a bootable system: a blank disk is
  formatted again at boot and the defaults apply. A disk that holds something that does not mount is not
  written to: the system comes up without it until `mkfs --erase-disk`
  ([filesystem.md](filesystem.md#which-disk-is-formatted-and-what-happens-to-the-others)).
  Settings reset deletes only `/etc/settings.conf`.
* Updating means replacing the image as a whole: a signed image is written to the inactive slot and the old
  one stays as the fallback ([updates.md](updates.md)); the data partition is not replaced.

Layout details (ARM64): `soc/qemu-virt/link.ld` starts the image on a 2 MB boundary; `arch/arm64/start.S` maps
the 2 MB blocks that hold code and read-only data (up to `_rx_end`) read-only and executable and the rest of RAM
read/write and non-executable. amd64 does the same with its own tables ([amd64-qemu.md](../platforms/amd64-qemu.md)).

Not done (**Planned**): a hardware root of trust for the boot chain (see the limits in
[updates.md](updates.md#limits)).
