# Adding another Intel GPU

For a contributor, person or AI, who has a PC with an Intel integrated GPU that MeoOS does not drive yet. The
design is in [intel-gpu-design.md](intel-gpu-design.md) (display) and
[intel-render-design.md](intel-render-design.md) (rendering); read [coding-style.md](../development/coding-style.md) and
[CONTRIBUTING.md](../../CONTRIBUTING.md) before writing code.

**A wrong register write can hang the whole machine.** Follow [the order of the tests](#first-tests-on-a-machine)
and use a machine whose data you have a copy of.

## What works today

One chip: `8086:4C8B`, UHD Graphics 730 (Rocket Lake, Gen12). The reference machine is an i5-11400, UHD 730,
1920x1080 over HDMI. On it the display driver has taken over the screen, page flips, `igdperm` and `vkcompute`
`igdhang`, `igdspec` and `vkcompute` have passed and the GPU composer has drawn the desktop, with builds started by
`kexec`. `igdiso` still fails on four registers; the latest changes and a cold boot with `IGD=1` have not run:
["State" of the rendering](intel-render-design.md).

A second generation has its display part: `8086:162B`, Iris Graphics 6100 (Broadwell, Gen8), for the MacBook Pro 13
(Early 2015). It is **built and host-tested, not run on hardware** ([mbp2015-plan.md](../platforms/mbp2015-plan.md), track G).

With any other id:

| Part | Other Rocket Lake ids (`4C80 4C8A 4C8C 4C90 4C9A`) | `162B` (Broadwell) | Any other id |
|---|---|---|---|
| Display (`IGD=1`) | the driver takes the screen (`igd_match()` in `drivers/intel/igd.h`), **never tested** | the module `intel_gen8` takes the screen (`MODULES=1` only), **never tested** | does nothing and logs nothing |
| Rendering (`IGD_RENDER=1`) | logs `the figures of this chip are not known: not started` | none: no Gen8 render code yet | does nothing and logs nothing |
| HDMI sound (`IGD_AUDIO=1`) | does nothing: `4C8B` only | none | the same |
| Register dump (`IGD_DUMP=1`) | as `4C8B` | the Gen8 registers; every `16xx` id | less of it, by family |
| Desktop | on the firmware's screen or the taken one, drawn by the CPU | the same | on the firmware's screen, drawn by the CPU |

Without `IGD=1` and `IGD_RENDER=1` none of the display or rendering code is linked. A PC image (`pc-image`) does
include HDMI sound unless built with `IGD_AUDIO=`.

## How the driver is split

```mermaid
flowchart TD
    mesa["Mesa ANV + libdrm (sdk/tools/libdrm)"] --> core["/dev/gpu0 core (proc/gpu*.c): any GPU"]
    core --> render["render.c, context.c, execbuf.c, query.c, ppgtt.c"]
    render --> guard["render_guard.c, turns.c, igd_guard*.c: deadline, memory per program"]
    guard --> engine["execlists.c, lrc.c"]
    engine --> tables["per chip: chip.c (figures), gt.c (i915's set-up)"]
    disp["igd.c, igd_c3os.c: the firmware's screen"] --> ggtt["ggtt.c: global GTT"]
    disp --> gen["igd_gen12.c or igd_gen8.c: one generation table per build"]
    engine --> ggtt
```

All files are in `drivers/intel/` unless named otherwise.

| Part | Files | What it does |
|---|---|---|
| Core | `proc/gpu.c`, `gpu_sync.c`, `gpu_resv.c` ([gpu-device.md](gpu-device.md)) | handles, buffers, fences, syncobjs; knows no chip |
| Chip table | `chip.c` | dual subslices, execution units, timestamp clock, from register values read once per id |
| Display | `igd.c`, `igd_c3os.c`, `igd_regs.h`, `igd_flipcmd.c`, `igd_dump.c` | takes over the plane the firmware lit: page flips, cursor, vertical blank. **It sets no mode** |
| Generation tables | `igd_gen.h`; `igd_gen12.c` (with `igd_regs.h`, `engine_regs.h`); `igd_gen8.c` (with `igd_gen8_regs.h`) | what the display core reads and writes differently per generation; each driver build links one ([Generations](intel-gpu-design.md#generations)) |
| Modules | `intel_gpu.c` (Gen12 ids), `intel_gen8.c` (Gen8 ids) | one module per generation, each listing only its own ids, so a machine loads one generation's code ([gpu-driver-module.md](../drivers/gpu-driver-module.md)) |
| Rendering | `render*.c`, `execlists.c`, `lrc.c`, `gt.c`, `ppgtt.c`, `ggtt*.c` | one address space per open file, one batch at a time on the render or copy engine, polled; reset of a hung engine, banned context, watchdog |
| Access | `render_guard.c`, `render_c3os.c` | root and the composer may submit; `igdaccess programs` lets apps in after four tests pass in this boot |
| Mesa | `tools/anv/build.sh`, [libdrm](libdrm.md) ([vulkan-package.md](vulkan-package.md#amd64-anv)) | unmodified ANV (Mesa 26.3.2), built with `-Dvulkan-drivers=intel` |

`execlists.c` writes only the registers that its `allowed()` accepts. Keep that: a new register is a new line there.

## What is fixed for this chip

**To be made per chip.** A second chip of another generation needs each of these behind the chip table, with the
`4C8B` values unchanged. The list is from reading the code and may not be complete. For the display, most of it
now sits in the generation table (`struct igd_gen` in `igd_gen.h`): pipe power wells, plane format and stride,
cursor set-up, the interrupt tree and the GT layout the GTT search reads. A new generation's display is a new
`igd_genN.c` and a module that links it; the rows below that name the render side are still Gen12 only.

| Where | Fixed today |
|---|---|
| `igd_match()` (`igd.h`) | the six Rocket Lake ids (Gen12 table); `igd8_match()` (`igd_gen8_regs.h`) holds `162B` (Gen8 table) |
| `chip.c`, `chip.h`, `query.c` | one entry (`4c8b`); Gen12 fuse layout: one slice, 6 dual subslices of 16 units; two engines listed; no HWCONFIG blob |
| `hdmi_audio_c3os.c`, `hdmi_audio*.c` | literal `0x4c8b`; DDI B; Gen12 audio, PLL and clock registers |
| `igd_regs.h`, `igd_gen12.c` | 3 pipes, 5 planes; Gen11+ plane format bits and interrupt tree; pipe power well numbers; DBUF slices of 1024 blocks; cursor watermark (all in the Gen12 table now) |
| `execlists.c`, `scanout_below()` | the same display registers, read again by the render side |
| `ggtt.c`, `ggtt.h` | entry format, table size from `GGC`, 32 fence registers; forcewake and engines come from a `struct ggtt_layout` per generation; `ggtt_plane_bytes()` is Gen12 plane math (Gen8 has `igd8_plane_bytes()`) |
| `execlists.h` | global GTT range from entry `0x20000` (needs a table of 2 MB or more), 22 pages of context image |
| `engine_regs.h` | render and copy bases, the two forcewake domains, TLB invalidation registers |
| `execlists.c`, `reset()` and `set_up()` | reset bits in `0x941c`; `GFX_MODE` bits; PAT registers; submission through `0x510` and `0x550` |
| `lrc.c`, `lrc.h` | the register layout of the context image and where it may end; descriptor bits; aux table invalidation; `PIPE_CONTROL` flags |
| `gt.c`, `gt.h` | Rocket Lake's workarounds, MOCS table, non-privileged register slots, per-context and per-client registers, `R_PWR_CLK_STATE` for one slice; `leaky_regs` in `execlists.c` |
| `ppgtt.c`, `render_c3os.c` | 48-bit four-level tables with Gen12 entry bits; `clflush`, and a shared CPU/GPU cache (LLC) assumed |
| `privtest.c`, `isotest.c`, `spectest.c`, `denytest.c`, `hangtest.c`, `testbatch.c` | Gen12 command encodings and register lists; `igdiso` tries only those registers |
| `tests/host/` | `execlists_test.c` and `igd_test.c` model this chip; `render_test.c` expects `4c8b` in the table and `4c8a` not; `igd_test.c` expects a Tiger Lake id to be refused |

## Adding a chip, step by step

1. **Identify it.** Boot a normal build ([pc-boot.md](../platforms/pc-boot.md)) and read the `[pci] 00:02.0 8086:xxxx` line.
2. **Collect the facts** from Intel's manuals for that generation, and from i915 files with an MIT header: the
   registers in the table above, the workarounds and MOCS table of this GT, forcewake, reset, the context image,
   the page table entries, the display's pipes and power wells. Write down where each number comes from.
3. **Read the chip's figures** (`0x9134`, `0x9138`, `0x913C`, `0xA26C`, `0x0D00`, `0x44074`, as in
   `struct igd_chip_regs`). MeoOS cannot read them before the chip is in the table. A Linux live system on the same
   machine can, for example with `intel_reg read` of igt-gpu-tools (**not tried by us**).
4. **Table entries:** the id in `IGD_DEVICE_IDS` (`igd.h`), which `igd_match()` and
   the device list of the module share, a `known[]` entry in `chip.c`. For another Rocket Lake id that may
   be all the code (**untested**). A Broadwell id goes into `IGD8_DEVICE_IDS` (`igd_gen8_regs.h`).
5. **Another generation:** a generation table `igd_genN.c` (as `igd_gen8.c`) with its own register header and
   `igd_gen_for()`, a module file (as `intel_gen8.c`) whose list holds only that generation's ids, and the module
   in `soc/qemu-pc/soc.mk` and the `Makefile`. The shared files stay shared; no second copy of `igd.c`. For the
   render side, move each value of the list above behind a per-chip description, chosen once by id. Do that
   first as a change that does not alter what `4C8B` does, then add the chip. An id that is not listed stays
   refused.
6. **Tests:** `make -C tests/host` (on macOS with `SDKROOT=$(xcrun --sdk macosx --show-sdk-path)`) and
   `make -C tests/host check-kernel`. Extend `render_test` (table, queries, image words), `execlists_test` (a
   model of the new chip's registers), `igd_test` and `glue_test` (display; `igd8_test` and `igd_gen_test` show
   how a second generation is tested beside the first), `render_guard_test` if the guard changes. A model shows that the code does what you read, not that the chip does.
7. **Keep for the other chips:** unknown ids refused; the global GTT rule
   ([where in the global GTT](intel-render-design.md#where-in-the-global-gtt)); nothing written to the GPU at
   boot by `IGD_RENDER`; one address space per file; the `allowed()` list; the guard.

**Mesa** is built outside this repository; the options are at the top of `tools/anv/build.sh`. ANV knows chips by id and needs no change for Gen9 and newer. It may ask `/dev/gpu0` things that
`query.c` refuses; the trial in QEMU ([device discovery](intel-render-design.md#device-discovery)) used a
throwaway engine that is not in the repository.

## First tests on a machine

Rules for every step:

- Boot from a USB stick. **Nothing may write to an internal disk:** no installer, no `DISK_INTERNAL_*` or
  `DISK_PIN_*` flags.
- Set up the firmware as in [intel-gpu-design.md, section 6](intel-gpu-design.md#6-preparing-the-pc): the
  integrated GPU drives the screen, VT-d off.
- Keep a second stick with a build **without** the driver.
- Run the test commands as root, over SSH or from the Terminal app (`su`,
  [pc-gpu-test.md](pc-gpu-test.md#turning-the-gpu-desktop-on-and-off)). SSH needs a network card MeoOS drives
  ([e1000e.md](../drivers/e1000e.md)).
- A hang may need the power button. After one, `SENOS/LAST.LOG` on the stick holds the previous boot's log.
- **Stop at the first result that is not the expected one.** Save the log, switch off, find the cause. Do not
  repeat the step unchanged.
- **The global GTT above the firmware's range is DRAM noise after a cold power-off**, present bits included. Never
  treat "present" there as proof that an entry is in use.
- `KEXEC=1` lets you try a kernel while the stick keeps its own ([kexec.md](../kernel/kexec.md)).

Build with `make SOC=qemu-pc BUILD=<dir> <flags> SSH_KEY=<public key file> IGD_AUDIO= pc-image`, one build folder
for each set of flags, since `make` does not rebuild objects when only a flag changes. It writes
`<dir>/senos-pc.img`, an image of a whole stick. Set `PC_DISK_SECTORS` to your stick's size in 512-byte sectors
and write the image to the stick with a raw image writer; **this erases the stick**, so check the device name
twice.

| # | Flags and command | Good result | On failure |
|---|---|---|---|
| 1 | none; read the log | desktop on the firmware's screen; `[pci] 00:02.0 8086:xxxx` | fix booting first ([pc-boot.md](../platforms/pc-boot.md)) |
| 2 | `IGD_DUMP=1`: the read-only register dump (below); wait two minutes, then read the log | `[igd-dump]` lines ending in `done:`; DMA remapping `off`; the plane's registers and the GTT entries under it | a log that ends at a `step` line names the read that hung |
| 3 | `IGD_RENDER=1`, with the chip already in `chip.c`; `ggttdump /root/ggtt.bin`, then `ggtt_check` on your computer ([where in the global GTT](intel-render-design.md#where-in-the-global-gtt)) | a range is chosen. Reads only; engine and fence registers show as 0 | do not go on: the rule or the table size does not fit this chip |
| 4 | `IGD=1` | `[igd] xxxx pipe A: WxH, one buffer, ...` (the pipe may differ); picture unchanged | the line names the failed check; the screen stays the firmware's |
| 5 | `IGD=1`; `screenflip test 10` | torn bars without flips, whole bars with them; `screenflip: PASS` | `screenflip off` or restart |
| 6 | `IGD_RENDER_TEST=1 KEXEC=1`; `gpurender`, then `gpurender copy` | `gpurender: PASS`; wait for `the engines are as they were` | [the first experiment](intel-render-design.md#the-first-experiment) lists each outcome |
| 7 | `IGD=1 IGD_RENDER=1 KEXEC=1`; `igdmode guarded`, then `igdperm`, `igdhang`, `igdiso`, `igdspec`, one at a time; `igddeny` in normal mode | each ends in `PASS`. Guarded mode logs every step and holds writes to the stick | `igdiso: FAIL`: keep it root only. A hang or reset: stop |
| 8 | `igdmode normal`; install `meo-vulkan`, `tri`, `vkcompute`, `vk-triangle`; run `tri` (off screen) and `vkcompute` | `tri: passed`, `vkcompute: PASS` | `a batch did not finish` in the log: the engine's registers follow |
| 9 | `vk-triangle 20 1920 1080` (a window), then `screenflip on` | `N frames in ...` with N above 0 | stop; save the log |
| 10 | `COMPOSER_ROOT=1 COMPOSER_ROOT_TEST_IMAGE=1` added: the composer ([pc-gpu-test.md](pc-gpu-test.md)) | `composer status` shows frames and no failures | kill it: the CPU draws the desktop again |

The packages and how to copy them: [vulkan-package.md](vulkan-package.md#amd64-anv) and
[pc-gpu-test.md](pc-gpu-test.md). The test commands and their last lines:
[intel-render-design.md](intel-render-design.md#the-tests-of-a-machine-over-ssh). `igdaccess programs` is allowed
only after step 7 passes entirely.

Step 2 is a kernel that holds the dump **in place of** the driver and has no code that writes to the chip; the
build refuses it together with `IGD=1`, `IGD_RENDER=1`, `IGD_AUDIO=1` or `AUDIO=1`. It also reads a chip that is
not listed, less of it by family, and only when the firmware's screen is on it
([register dump](intel-gpu-design.md#8-register-dump)). On a chip that is not listed it has not run on hardware.

## Sending logs

Over SSH: `ssh root@<address> dmesg > log.txt`. Without a network: `SENOS/KERNEL.LOG` (and `LAST.LOG`) on the
stick's first partition. `/var/log/messages` keeps older boots. `/proc/syslog` is **not** the log, only the state
of the log writer.

Send only the GPU's lines, plus the output of the test commands and any `*** EXCEPTION` block:

```sh
grep -E '\[(pci|vtd|igd[a-z-]*|compose)\]' log.txt > gpu-log.txt
```

Read the file before sending it. Remove serial numbers, MAC and IP addresses, host and user names, disk and volume
names, device and monitor names and file paths. **Never send a raw global GTT or memory dump** (`ggtt.bin`
included): it holds old contents of RAM. Send what `ggtt_check` prints.

## Sources and licences

- Intel's public Programmer's Reference Manuals
  ([index](https://www.intel.com/content/www/us/en/docs/graphics-for-linux/developer-reference/1-0/hardware-specs.html)).
- Linux i915: copy or restate only from files with an MIT header or the MIT text. Keep the notice and list the
  file and Linux version in [NOTICE.md](../../NOTICE.md) and [third-party-notes.md](../project/third-party-notes.md), in the same
  commit. **Nothing from GPL-only files**, Linux `sound/` included.
- No firmware blobs (DMC, GuC, HuC). A chip that cannot work without one needs a discussion first.
- Mesa is MIT.
- MeoOS is AGPL-3.0-or-later. Some files are also published under MIT by the App SDK, among them
  `sdk/include/gpu_abi.h` and `sdk/tools/libdrm/` ([licensing.md](../project/licensing.md)). Add no licence headers of your
  own; the contribution terms are in [CONTRIBUTING.md](../../CONTRIBUTING.md#licence).

## Wanted chips

Easiest first. **None of these is tested by us.** The notes are from reading Mesa 26.3.2 and i915 on 2026-12-27;
check them before relying on them.

| Chips | Generation | Known | Missing |
|---|---|---|---|
| Rocket Lake `4C80 4C8A 4C8C 4C90 4C9A` | Gen12 | the same engine and display as `4C8B` | figures in `chip.c`, a test run, HDMI sound ids |
| Tiger Lake (11th gen mobile), Alder and Raptor Lake (12th to 14th) | Gen12 family | execlists on Tiger Lake; Mesa's docs expect GuC firmware from Alder Lake-P on, and we load none | GT set-up, figures, display differences; whether execlists is enough on Alder and Raptor Lake |
| 6th to 10th generation Core | Gen9, Gen11 | execlists, full 48-bit per-process tables, ANV supports Gen9 and newer, i915 leaves GuC off | the whole per-chip list; older display registers (Gen9) |
| 5th generation (Broadwell) | Gen8 | display part built for `162B` (module `intel_gen8`, page flips run on a MacBook); execlists; needs Mesa's second driver `hasvk`, which supports Gen8 fully | interrupts and cursor on a MacBook, the render side (track G3 of [mbp2015-plan.md](../platforms/mbp2015-plan.md)), a `hasvk` build in `tools/anv/`, the other `16xx` ids |
| 4th generation (Haswell) | Gen7.5 | no execlists: ring submission and an aliasing 31-bit address space; `hasvk` calls its support incomplete | a second engine back end. CPU drawing suits it best; the display part alone is the useful goal |
| Arc and other discrete cards | Xe | own video memory, GuC required | a project of its own, not a table entry |

## What a pull request contains

One feature per pull request ([CONTRIBUTING.md](../../CONTRIBUTING.md#pull-requests)):

- the chip id, revision and machine (processor, screen size, connector);
- the cleaned log of each test step above, and which steps were not run;
- the source of each new register or value, with its notice;
- host tests for the new chip, and the existing ones still passing;
- the docs: this page's lists, the design docs, [NOTICE.md](../../NOTICE.md).
