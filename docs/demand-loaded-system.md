# System programs read from the disk when used

The system programs are linked into the kernel image. A system started from an A/B slot does not keep them in
RAM: it gives their memory to the page pool and reads a program from the running slot when it is run. Code:
`proc/sysimg.c`, `tools/mksysimg.py`, the `.sysimg` section of `soc/qemu-virt/link.ld`, `page_pool_add` in
`proc/page.c`, `platform_slot` in `soc/qemu-virt/platform.c`.

## 1. What it saves

Measured on ARM64 with 128 MB, `MemFree` in `/proc/meminfo` after the console login, an A/B disk: 107,529 kB
before, 117,750 kB after: **10 MB more**. The region is 10 MB in a release build (12 MB with `TESTS=1`); what is
used of it again is only the pages of programs that run. The image on the disk did not grow.

Still resident: the kernel and its built-in commands, the fonts, other constants and data, and on machines with a
disk also the 4 MB RAM disk that is only used without one (not part of this).

## 2. How

* `.sysimg` is in 2 MB blocks of its own. After the disk is found and before the first process (`procs_init`),
  `sysimg_release` asks the platform for the running slot; if there is one, the blocks become writable,
  non-executable memory (`arch_mm_make_data`) and join the page pool.
* A program is a source of the page cache (`struct pgsource` in `include/pagecache.h`), not a file: its segments
  are mapped from the cache as those of a program on the disk are, page by page as they are touched, with the
  same read-ahead. Pages that no process maps are dropped when the pool is short. Nothing is ever written.
* The bytes of a page are at `slot_off[slot] + 4096 + (address - load_addr)` on the whole disk, inside the
  `payload_size` of the slot's header. The data partition and its file system play no part: a data disk that does
  not mount still has its programs.
* **Every page read is checked** against a SHA-256 sum made at build time (`tools/mksysimg.py`). The sums are
  constants of the kernel, so the signature the loader checked covers them.
* **Without an A/B disk** (`-kernel`, amd64, a plain disk) nothing changes: the programs stay in RAM, mapped
  straight from the image, and their blocks stay read-only.

The slot format, the loader, updates and rollback are unchanged. The running slot is never written.

## 3. When a page cannot be had

A read error and a wrong sum are logged as different things (`[sysimg] ...`); the read is tried once more. Then
the process that needed the page fails: `exec` with `EIO`, or the process is ended at the page it touched. Other
programs go on. `sysimg_damaged()` is true from the first wrong sum.

The slot is not marked bad. The loader hashes the whole slot at every boot: if the active slot fails that and the
other one passes, it boots the other; if neither does, it halts.

A slot on trial is then not confirmed, by the health check or by `update confirm` ([updates.md](updates.md)). A
slot that was confirmed before stays as it is. A damaged program that nobody runs before the confirmation is not
noticed. `update status` and the Software Update page say that the running slot is damaged ([updates.md](updates.md)).

## 4. Tests

On an A/B disk, by hand (2026-12-25): `maptest`, `ipctest`, `locktest` pass with the programs read from the slot;
a byte of one program changed on the disk after the loader's check fails that program only, and the next boot
refuses the slot. There is no automated test of this yet; `tools/update-test.py` runs A/B disks and so starts its
programs this way.

## 5. Still open

* Should programs without which the system cannot go on (`permd`) be kept loaded, or halt it when they fail?
* A source shares the file system's lock for its reads; a lock of its own would let programs load while the
  data disk is busy.
