# Intel integrated graphics: design and bring-up plan

Target machine: a desktop PC with an Intel Core i5-11400 (Rocket Lake, **UHD Graphics 730**, PCI id
`8086:4C8B`) on an MSI MAG B560 TORPEDO board. The same display engine (Intel "Gen12") is in every Rocket
Lake desktop processor.

**Status: the display driver has run on the target PC** (2026-12-27, a build started with `kexec`): it took over
1920x1080 on pipe A, the desktop was shown and `screenflip test` passed. A cold boot with it has not been run, and
a normal build does not link it (`IGD=1` adds it). Its register sequences also run against a mock on the build
machine. What the render side has done there: [intel-render-design.md](intel-render-design.md), "State".
Every statement below about what the hardware does comes from Intel's manuals
and is marked with its source; the section [What is tested where](#9-risks-and-what-stays-untested-until-hardware) says exactly what
has been checked and how.

Legend for sources, used throughout:

| Mark | Meaning |
|---|---|
| `[RKL]` | confirmed in the Rocket Lake Programmer's Reference Manual (PRM) |
| `[TGL]` | confirmed in the Tiger Lake PRM (same Gen12 display engine; Rocket Lake has no display volume of its own) |
| `[i915]` | known only from the register headers of Linux i915 v6.12 (read to cross-check numbers; no code copied) |
| `[U]` | unverified: an assumption that the first runs on the PC must confirm |

## 1. Stages

The plan trades features for size and safety: the screen is lit by the firmware, and MeoOS adds only what a
firmware framebuffer cannot give. A full mode-setting driver is ten times larger and is deferred.

| Stage | What | Size (lines) | Firmware / blobs | State |
|---|---|---|---|---|
| 1 | Firmware framebuffer (UEFI GOP) behind `sdk/include/display.h` | 26 (`drivers/video/bootfb.c`) on top of the display interface. Plus the GOP hand-over in the amd64/UEFI loader (not in the tree) | UEFI GOP at boot; no blob | written; host-tested; waits for the UEFI loader |
| 2 | Native driver that **inherits the firmware's plane**: vertical blank, page flips, hardware cursor. No mode set | 831 written: `igd.c` 426, `igd_regs.h` 138, `igd.h` 112, `igd_c3os.c` 155. Expect 900-1100 after hardware fixes | UEFI GOP must have lit the screen on the iGPU; no blob | written; host-tested against a mock; never on hardware |
| (deferred) | Full mode set: PLLs, DDI / combo PHY, DisplayPort link training and AUX, HDMI, EDID, hot-plug, power wells, watermarks | estimate 6,000-10,000 | none required; DMC blob optional (deeper power saving only) | not started |
| 3 | 3D: Vulkan (Mesa ANV), OpenGL on top (Zink) | see [vulkan-plan.md](vulkan-plan.md) | none required for Rocket Lake (GuC/HuC not needed) | plan only |

### Stage 1: firmware framebuffer

The boot loader reports the framebuffer that UEFI GOP left on screen in `struct boot_fb`
(`include/bootfb.h`): address, size, pitch, channel positions and, if known, the PCI device that scans it
out. `bootfb_display_open()` maps it write-combining with `arch_map_io()` and wraps it in the
plain-framebuffer backend of `drivers/display_core.c`. Both XRGB (blue first) and XBGR (red first, some
firmware) are accepted; for XBGR `present()` swaps red and blue while copying and `mode.front` is NULL.

- Works on any GPU the firmware can drive, including the NVIDIA card.
- No vertical blank, no hardware cursor, no resolution change. Tearing is possible.
- Risk: low. The only hardware-specific part is the hand-over, which belongs to the amd64 port.

### Stage 2: native driver, firmware plane inherited

`intel_igd_open()` (glue, `igd_c3os.c`) and `igd_attach()` (core, `igd.c`) take over the plane the firmware
set up, on whichever pipe it chose. Nothing is reprogrammed: no clock, no port, no timing. The driver adds:

- **Vertical blank**: by polling the hardware frame counter (`PIPE_FRMCNT`) once per millisecond, or by
  interrupt (`IGD_USE_IRQ`, see "Interrupts" below).
- **Page flips** ([Page flips](#page-flips)): two buffers of the driver's own; a finished frame is shown by
  writing `PLANE_SURF`, which takes effect at the next vertical blank. No tearing. **Gen8 turns them on by itself**
  when the display starts (`flips_at_start` in its table). On Gen12 they are **off after a boot**, until the
  `screenflip` command (or a build with `IGD_USE_FLIP=1`) turns them on. `screenflip off` works on both. A crash
  screen ends the flips first, so that it has a visible buffer to draw in.
- **Hardware cursor** (`IGD_USE_CURSOR`): the pipe's cursor plane, 64 x 64 ARGB.

The three switches (`IGD_USE_IRQ`, `IGD_USE_FLIP`, `IGD_USE_CURSOR`) are compile-time and **default to 0**:
with the defaults the driver attaches, reports the mode, gives the vertical blank by polling and, on a generation
without `flips_at_start`, copies rectangles into the firmware's single buffer.

**Take-over rules** (the code reads only, until every check has passed):

1. `00:02.0` must exist, be class 0x03, vendor 0x8086 and one of the Rocket Lake ids.
2. There must be a boot framebuffer, and if the loader named its owner, the owner must be `00:02.0`.
3. DMA remapping for `00:02.0` must be known to be off ([DMA remapping](#dma-remapping-vt-d)). This is asked
   before the first write to the device: enabling it and sizing its BARs already write its configuration space.
4. BAR0 (registers + GTT) and BAR2 (aperture) must map; BAR0 must be at least 16 MB.
5. A pipe (A, B, C in that order) must have its transcoder and plane 1 enabled.
6. Plane format must be 8:8:8:8 RGB, order B-G-R-X, linear (not tiled), not rotated, not mirrored.
7. Plane size must equal the pipe source size; plane position and offset must be 0; stride >= width * 4.
8. The surface must lie inside the range both the GTT and the aperture cover.
9. The boot framebuffer address must be either `BAR2 + PLANE_SURF` or the physical address in the GTT entry
   of that surface. With two screens lit, the pipe that shows the boot framebuffer is taken.

If any check fails, the glue (rules 1-4) returns NULL or `igd_attach()` returns an error (`igd_strerror()`,
rules 5-9), one line is logged (none for rule 1: another graphics device is not an error), and
`display_open()` falls through to the firmware framebuffer of stage 1. A pipe scaler bound to the whole pipe
(panel fitter) is only noted (`scaled`), not refused: the plane is still 1:1 with the pipe source.

**Giving the screen back.** `display_restore_firmware()` (`sdk/include/display.h`) puts the cursor off and the plane
on the firmware's buffer (`igd_release()`). The amd64 PC calls it before a kexec, a restart and a power-off,
where it also unmaps the driver's GTT entries, and when the boot console or the panic screen takes the screen
for a fault. It waits two frames, at most 100 ms, without switching tasks. With flips never turned on and the
cursor off nothing is written. The driver
enables memory decoding only (`pci_enable_memory()`), so that `pci_stop_all()` leaves bus mastering as the
firmware set it. The native backend passes through the platform's screen gate like the boot framebuffer, so the
boot console keeps the screen until a key is pressed.

The pages of the screen buffers and the cursor image are flushed from the CPU's cache before they are mapped: the
display engine does not look there.

**Global GTT for the cursor.** `igd_ggtt_map()` hands out the cursor image's entries: a bump allocator that works
**downwards** from `min(GTT size, aperture size, 4 GB - 1 MB)` to one page above the firmware's framebuffer, or to
the highest entry that is present. It refuses a range that an enabled plane or cursor of a powered pipe reads. On
the tested PC the table above the firmware's block is full of noise, much of it with the present bit, so this
refuses there: the screen buffers of the page flips are placed by the rule below instead.

### Page flips

**The buffers.** Two, of the screen's size and in the format and pitch of the firmware's plane, in contiguous pool
pages. They are allocated when flips are first turned on and kept.

**Where in the global GTT** (`drivers/intel/ggtt.c`, the same rule the render side uses):

- The firmware's block is the run of entries from 0 on that maps one piece of memory in order; the screen must
  lie inside it, else nothing is done.
- The range is looked for from `block + 4 MB` upwards, inside the aperture and below entry `0x20000` (512 MB),
  where the render side starts. The two can never take the same entries.
- Each entry of the range, guards included, must be either not present or unable to be a mapping: bits set above
  the address field, or an address where the machine has no memory. An entry that could be one moves the range.
- The whole range is then written: 8 entries of a scratch page, the first buffer, 8 scratch entries, the second
  buffer, 8 scratch entries. Every entry is read back; one that differs clears the range again.
- No engine register and no fence may point into the range ([the rule](intel-render-design.md#where-in-the-global-gtt),
  step 3). To read them the driver asks for forcewake (`0xA188`, `0xA278`, then `0xA540`, `0xA560` for the video
  engines) and gives each back; a domain already held, a video engine in use or one that does not wake refuses the
  flips.
- A final release (kexec, restart, power-off) writes the range back to not present, after the display has confirmed
  the firmware's buffer. Without that confirmation the entries stay and a kexec goes through the firmware
  ([stopping](intel-render-design.md#stopping-for-a-kexec-or-a-restart)).

**Caching.** The CPU writes the buffers only through the aperture (BAR2), which is write-combining, exactly as it
writes the firmware's framebuffer today, so a full-screen copy costs what a full-screen `present()` costs now and
no flush is needed. The pages were zeroed through the CPU cache, which the display engine does not look at, so
every line of them is flushed once, before the first write through the aperture. The `screenflip test` command
prints what a full-screen write takes on the machine.

**A frame** (`sdk/include/display.h`): `try_present()` (or `draw_begin()` and `draw_end()` for a caller that copies by
itself) writes into the buffer that is not on the screen and then writes `PLANE_SURF`. It never sleeps: while a
flip is pending it answers busy and calls `wake()` once when it has happened. `buffer_age()` says how old the
back buffer's picture is, so that the caller repaints what it owes; the driver keeps no damage. A caller that has
never asked for an age passes only what changed, so its `try_present()` does not flip: today's display server
draws as before until it asks. A plain
`present()` does not flip: it writes the newest buffer, and the other one's age becomes unknown.

**Knowing when it happened.** There is no interrupt yet. A task sleeps until about a millisecond before the
vertical blank (from the scan line), then looks at `PLANE_SURFLIVE` every millisecond. A flip not seen within
100 ms stops the flips: the newest picture is copied into the firmware's framebuffer, which is shown again, and a
line is logged.

**When flips are refused.** The plane is not where it was left, or is tiled; no contiguous memory; no range of the
table that may be taken; an entry that does not take its value. In each case the display goes on as before, with
one buffer, and the command prints why.

**The command** (root): `screenflip status`, `screenflip on`, `screenflip off`, and `screenflip test [seconds]`,
which draws moving vertical bars on the driver's own buffers, first straight into the visible one and then with
flips, and prints the measured refresh rate, the time to write a full screen, the time until a flip was seen and
the vertical blanks missed. It ends with `screenflip: PASS` or `screenflip: FAIL`. What the system presents during the test goes into the firmware's framebuffer, which
is shown again afterwards. It ends by itself (at most 60 s twice), also when the command is killed by a signal
that it can see.

**What the display server has to do to use this** (not done: `gui/`):

1. Present with `try_present()`; on false keep the damage, add to it, and go on when woken.
2. Just before, read `buffer_age()`. Keep the damage of the last few presents: pass the whole screen if the age is
   0 or older than the history, else this frame's rectangles and those of the previous `age - 1` presents.
3. The pointer stays part of the frame, so its old place belongs to that frame's damage.
4. Do not treat true as "visible": ask `presented(mark())`, and do not make frames faster than it says.

**Cursor.** The firmware gives the cursor no room in the display data buffer (DBUF) `[TGL vol 12]`, so the
driver looks, from the top of each powered DBUF slice downwards, for 32 blocks that no enabled plane or
cursor of any pipe uses, writes `CUR_BUF_CFG` and a level-0 watermark (enable, 2 lines, 8 blocks), and only
then offers the hardware cursor. The primary plane's allocation is never changed; if nothing is free there
is no hardware cursor. The image is premultiplied by alpha and padded to 64 x 64. A move writes control,
position, then base (the base write arms all three). A cursor entirely off screen is switched off, as the
manual requires.

**Interrupts.** Three levels: master (`GFX_MSTR_INTR`), display (`DISPLAY_INT_CTL`), and the registers of each
source (`DE_PIPE_*` per pipe; port, misc, Type-C hot plug, PCH; GT, GU misc and PCU beside the display). A
legacy INTx line is level triggered: it stays asserted while anything enabled is pending below the master
control, and a handler that cannot acknowledge it is called again for ever, which hangs the machine. The
rules:

1. **As shipped** (`IGD_USE_IRQ=0`) no interrupt is requested and the glue sets "INTx disable" in the PCI
   command register, so the device cannot assert the line, whatever the firmware left enabled. No GPU register
   is written for it.
2. **Before the line is routed** (`IGD_USE_IRQ=1`), `igd_irq_quiesce()` switches off the master control, every
   GT source, every powered pipe, and the port, misc, hot plug, PCH, GU misc and PCU blocks, and drops what was
   latched. A pipe without power is not touched. Panel self refresh registers are per transcoder and are not
   written: what they report arrives through the misc block, which is off.
3. **Only three events are enabled**, on the pipe that shows the screen: vertical blank, plane-1 flip done,
   underrun. Only vertical blank is used so far.
4. **The handler** follows the order of `[TGL vol 12]`: switch a level off, read, acknowledge exactly what was
   seen, switch it back on. It returns without touching anything when nothing is pending (shared line).
5. **Giving up.** If anything else is pending (a source nobody enabled), or more than 32 interrupts arrive
   without a new frame (a storm), the handler quiesces the device and leaves the master control off. If two
   frames pass while a waiter gets no interrupt, the waiter does the same. The glue then sets "INTx disable",
   logs one line (`[igd] interrupts given up (...)`) and polls. Interrupts stay off until the next boot.

What this cannot cover: a line that the firmware reports wrongly (the legacy "interrupt line" register under
the 8259) delivers the GPU's interrupt where nobody acknowledges it. The "two frames" rule only notices it
when a waiter runs. That is why the first boots use polling.

**Sizes and risk.** 831 lines today. The risk is not the size but that each register sequence is unproven;
see [Risks](#9-risks-and-what-stays-untested-until-hardware).

### Deferred: full mode set

Needed only for: changing resolution, hot-plug, a second monitor, waking the screen after suspend, or
lighting a screen the firmware did not light. Estimate 6,000-10,000 lines. For scale: Fuchsia's
`intel-display` is 31,416 lines without tests (Skylake, Kaby Lake, Tiger Lake), coreboot's libgfxinit is
30,478 lines of Ada. Rocket Lake specifics that would have to be researched first: PLLs DPLL0/1/4 with
Rocket Lake-specific `CFGCR` addresses `[i915]`, ports A, B, TC1, TC2 all on combo PHYs `[i915]`, and the
south display part of the Tiger Point PCH (not researched). This conflicts with "light and compact" unless
a real need appears, so it stays out.

### Stage 3: 3D

Vulkan through Mesa's ANV driver, OpenGL through Zink, as an optional package. Plan, prerequisites and the
kernel interface: [vulkan-plan.md](vulkan-plan.md). The 2D driver's obligations towards it are listed there
under "What the 2D driver must not block".

### Generations

The display core (`igd.c`, `igd_c3os.c`, `ggtt.c`, `igd_flipcmd.c`) is shared; what differs per GPU generation is a
table, `struct igd_gen` in `drivers/intel/igd_gen.h`, chosen once at attach by `igd_gen_for(vendor, device)`:

| Field | Gen12 (`igd_gen12.c`, Rocket Lake) | Gen8 (`igd_gen8.c`, Broadwell `162B`) |
|---|---|---|
| pipe power | `PWR_WELL_CTL1/2` state bits of wells 1, 3, 4 | pipe A and the eDP transcoder always on; B, C and transcoders A, B, C on the display well, bit 30 of `0x45400`/`0x45404` |
| `inspect()` | `TRANS_CONF` of the pipe, `PLANE_CTL` format `0x08 << 23`, `PLANE_SIZE`, stride in 64-byte units, pipe scalers | the eDP transcoder (`0x6F000`) when `TRANS_DDI_FUNC_CTL_EDP` selects the pipe, else the pipe's own; `DSPCNTR` format `6 << 26`, size from `PIPESRC`, stride in bytes, panel fitter |
| planes scanned out | 5 universal planes + cursor | primary, sprite + cursor |
| cursor set-up | DBUF blocks, `CUR_BUF_CFG`, `CUR_WM0` | `WM0_PIPE` cursor field raised to 8 if lower; restored at the final release |
| interrupts | `GFX_MSTR_IRQ` `0x190010` above `DISPLAY_INT_CTL` `0x44200`; flip done bit 3 | `0x44200` is the master (same layout); flip done bit 4 |
| GT for the GTT search | two forcewake domains with fallback; RCS, BCS, VCS, VECS (Gen11+ addresses) | one `FORCEWAKE_MT` domain; RCS, BCS, VCS, VCS2, VECS (`0x12000`, `0x1C000`, `0x1A000`) |
| render hooks | `intel_render_*` (with `IGD_RENDER=1`) | none |

Each generation file defines `igd_gen_for()`, so a build links exactly one: the module `intel_gpu` is the core with
`igd_gen12.c` (and render and HDMI sound), the module `intel_gen8` the same core with `igd_gen8.c` and nothing of
Gen12. Each module's device list holds only its own ids; `modules_init()` loads only the module that lists the GPU
at `00:02.0` ([gpu-driver-module.md](../drivers/gpu-driver-module.md)), so a machine loads one generation's code. The shared
sources are compiled once and linked into both modules. `intel_gen8` exists only with `MODULES=1`; a `MODULES=0`
kernel links the Gen12 table. The register dump (`IGD_DUMP=1`) is linked into the kernel and reads both
generations, since it must read a chip no driver lists.

Gen8 status: **built and host-tested (`tests/host/igd8_test.c`); page flips run on a MacBook Pro 13 (Early 2015)**
(`screenflip test 10`: 601 frames at 60.05 Hz, none missed). Interrupts, the hardware cursor and power off have not
been tried there. Its register facts are in
`drivers/intel/igd_gen8_regs.h` (Broadwell PRM, cross-checked with MIT i915 headers); what to check on a MacBook is
in [mbp2015-plan.md](../platforms/mbp2015-plan.md), track G.

## 2. The display interface and how the driver plugs into it

The contract (`struct display`: present with damage rectangles, vsync wait, optional hardware cursor) is
described in [display-interface.md](display-interface.md). What the Intel backend offers:

| Backend | `front` | vsync | async | hardware cursor |
|---|---|---|---|---|
| intel-igd, flips off (default) | the buffer | yes | no | if `IGD_USE_CURSOR` and DBUF room |
| intel-igd, flips on | the firmware's buffer (shown again for a fault) | yes | `try_present()` | same |

```mermaid
classDiagram
    class display {
        +mode
        +caps
        +present()
        +wait_vsync()
        +cursor_set()
    }
    class igd_c3os {
        +intel_igd_open()
    }
    class igd {
        +igd_attach()
        +igd_present()
        +igd_ggtt_map()
        +igd_cursor_set()
        +igd_irq()
    }
    class igd_host {
        mmio
        aperture
        alloc_pages()
        sleep_ms()
    }
    class bootfb {
        +bootfb_display_open()
    }
    igd_c3os ..> display : fills
    igd_c3os --> igd : uses
    igd --> igd_host : reaches the machine through
    bootfb ..> display : fills
    igd_c3os ..> boot_fb : platform_boot_fb()
    bootfb ..> boot_fb : platform_boot_fb()
```

`igd.c` touches the machine only through `struct igd_host`, so it runs against a mock on the build machine;
`igd_c3os.c` fills that structure from PCI, `screen_alloc()` and the boot framebuffer.
The second buffer is as large as the screen, so it comes from the page pool and not the kernel heap. The GTT itself
takes scattered pages, but `alloc_pages()` returns one address, so the run is contiguous.

**Opening the screen.** The boot screen opens a display before multitasking, where the native driver cannot
start yet; it takes over when the tasks run (`display_open_native()`).

```mermaid
sequenceDiagram
    participant K as kmain
    participant S as gui/splash.c
    participant C as display_core.c
    participant B as bootfb.c
    participant I as igd_c3os.c
    K->>S: splash_start()
    S->>C: display_open_early()
    C->>B: bootfb_display_open()
    B-->>S: firmware framebuffer, boot screen drawn
    Note over S: later, in a task: splash_display()
    S->>C: display_open_native(early), by the display server, after the modules
    C->>I: intel_igd_open(), registered by intel_gpu.c
    Note over I: iommu_translation() must answer IOMMU_OFF
    alt all take-over checks pass
        I-->>S: intel-igd (same plane, same mode)
    else refused
        I-->>S: NULL, the early display stays
    end
```

**A frame with page flips**:

```mermaid
sequenceDiagram
    participant G as display server
    participant D as igd.c
    participant H as plane registers
    participant W as igdflip task
    G->>D: buffer_age(), try_present(src, rects, wake)
    alt a flip is pending
        D-->>G: false
    else
        D->>D: copy the rectangles into the back buffer
        D->>H: write PLANE_SURF
        D-->>G: true
    end
    Note over H: takes effect at the next vertical blank
    W->>H: read PLANE_SURFLIVE until it shows the new surface
    W-->>G: wake()
```

**The panic screen and flips.** It draws into `mode.front`, the firmware's framebuffer; the kernel gives the screen
back (`display_restore_firmware()`) before it does.

## 3. Hardware facts

### PCI

- Device `00:02.0`, vendor `8086`, class `0x0300` `[TGL]`.
- Rocket Lake ids accepted by `igd_match()` `[i915]`: `4C80`, `4C8A`, `4C8B`, `4C8C`, `4C90`, `4C9A`.
  `[RKL vol 3]`: `4C8A` = UHD 750 (32 EU), `4C8B` = UHD 730 (24 EU), `4C90`/`4C9A` = UHD P750. Intel ARK
  lists the i5-11400 as "Intel UHD Graphics 730", device id `0x4C8B`. Revision 0 = A0, 1 = B0, 4 = C0.

| Config offset | Name | Facts | Used by the code |
|---|---|---|---|
| 0x10 (BAR0) | GTTMMADR | 64-bit, non-prefetchable, 16 MB. Registers in the first 2 MB (2-8 MB reserved); GTT entries at BAR0 + 8 MB, 8 MB long. Entries **must** be written through this alias: the device watches it to invalidate its TLB `[TGL]` | yes |
| 0x18 (BAR2) | GMADR | 64-bit aperture: a linear CPU window onto global GTT address space. Size from MSAC (0x60, bits 20:16: 0 = 128 MB, 1 = 256 MB, 3 = 512 MB, 7 = 1 GB, 0xF = 2 GB, 0x1F = 4 GB) `[TGL]`. Prefetch bit `[U]` | yes; size found by probing the BAR, MSAC not read |
| 0x20 (BAR4) | legacy I/O | | no |
| 0x50 | GGC (16-bit; mirrored at MMIO 0x108040) | bits 15:8 GMS, stolen memory size (0x00-0xEF: n * 32 MB; 0xF0-0xFE: 4 MB + (n - 0xF0) * 4 MB); bits 7:6 GGMS, GTT size (0 none, 1 = 2 MB, 2 = 4 MB, 3 = 8 MB; entries = size / 8, so 8 MB covers 4 GB); bit 2 VAMEN; bit 1 IVD `[TGL]` | GGMS only |
| 0xC0 | BDSM, stolen memory base | 64-bit, base in bits 63:20 on Gen11+ (not 0x5C, which is older parts) `[TGL]` `[i915]`. MMIO mirrors: DSMBASE 0x1080C0, GSMBASE 0x108100; stolen-reserved 0x1082C0 `[i915]` | no (the UEFI memory map must keep stolen memory reserved) |
| 0xAC (TGL) | MSI capability | 32-bit address only `[TGL]`. Offset on Rocket Lake `[U]`: `pci_irq_request()` walks the capability list | through `include/pci.h` |

All configuration offsets needed are below 256, so legacy port access is enough (no ECAM needed).

### DMA remapping (VT-d)

The display engine reads the GTT and the pixels by DMA. MeoOS programs no IOMMU: it writes physical addresses
into the GTT. If the firmware leaves a remapping unit active for `00:02.0` (pre-boot DMA protection does that
on some machines), those addresses are translated by the firmware's tables, or refused. The BIOS of the target
board may offer no switch for VT-d, so the driver does not assume anything: it asks the platform and starts
only on a clear "off".

```c
/* include/iommu.h */
enum iommu_state { IOMMU_OFF, IOMMU_ON, IOMMU_UNKNOWN };
enum iommu_state iommu_translation(unsigned segment, uint8_t bus, uint8_t devfn);   /* reads only; tasks only */
```

The driver asks for segment 0, bus 0, device 2, function 0 and writes only on `IOMMU_OFF`. It is opened from a
task (init or the display server, through `splash_display()`); the early boot screen never opens it. The default
in `drivers/iommu.c` is weak and answers `IOMMU_UNKNOWN`. The amd64 PC platform
implements it (`soc/qemu-pc/dmar.c`, the table parsed in `dmar_tables.c`); other platforms answer unknown. The log line is
`[igd] DMA remapping (VT-d) for 00:02.0 is on|unknown: not started`, and the screen stays the firmware's.

In the amd64 PC platform (built with `IGD=1`, `IGD_RENDER=1`, or `AUDIO=1` for the sound driver that also asks, so that other images hold none of it), reading only; written and tested on made-up tables (`tests/host/dmar_test.c`), **not
run on a PC**:

| Step | Answer |
|---|---|
| No ACPI RSDP, or a table that cannot be mapped or is malformed | `IOMMU_UNKNOWN` |
| Valid ACPI tables without a `DMAR` table | `IOMMU_OFF` |
| Find the unit (DRHD, type 0) of PCI segment 0 whose device scope names bus 0, device 2, function 0 (an endpoint entry); if none does, the unit of segment 0 with `INCLUDE_PCI_ALL` (flags bit 0). Neither | `IOMMU_UNKNOWN` |
| The unit's registers cannot be mapped, or read as all ones | `IOMMU_UNKNOWN` |
| `GSTS` (0x1C) bit 31, `TES`, is set | `IOMMU_ON` |
| `CAP` (0x08) reports protected memory regions (bit 5 `PLMR` or bit 6 `PHMR`) and `PMEN` (0x64) has bit 31 `EPM` or bit 0 `PRS` set | `IOMMU_ON` |
| Otherwise | `IOMMU_OFF` |

Only the unit that covers the GPU matters: client Intel processors give the integrated graphics a unit of its
own `[U]` (for this board), and another unit being active does not affect it.

Why `TES` alone is not enough: with protected memory regions enabled and translation off, the unit still
blocks every DMA request into those regions, without recording a fault. Firmware uses them to protect memory
before the operating system runs, and Linux switches them off itself. MeoOS does not know whether its buffers
would fall inside them, and does not write VT-d registers, so they count as `IOMMU_ON`. Interrupt remapping
(`GSTS` bit 25) does not concern DMA and is not tested; as shipped the driver uses no interrupt.

Sources: register offsets and bits, and the choice of the unit, from Linux v6.12 `drivers/iommu/intel/iommu.h`,
`iommu.c` and `dmar.c` (GPL-2.0, facts only); the behaviour of protected memory regions from the description of
`PMEN_REG` in Intel's 12th generation processor datasheet, volume 2. The VT-d architecture specification
itself was not read, and there is no such statement for Rocket Lake in what was read `[U]`.

### Global GTT

- Flat table of 64-bit entries, 4 KB pages; bit 0 = present; address from bit 12 (manual: 39 address bits
  on client parts; `IGD_PTE_ADDR_MASK` uses bits 45:12 as i915 does); bit 1 (local memory) exists only on
  discrete cards `[TGL vol 6]` `[i915]`.
- Map: write the entry at `BAR0 + 8 MB + (offset / 4096) * 8`, then write 1 to `GFX_FLSH_CNT` (0x101008)
  `[TGL]`.
- Where the firmware framebuffer is: i915 reads `PLANE_SURF & ~0xFFF`, expects `PLANE_OFFSET == 0` and
  stride = `PLANE_STRIDE * 64`, and assumes the offset in stolen memory equals the GTT offset (marked FIXME
  in its source). That the GOP-reported address equals `BAR2 + PLANE_SURF` is `[U]`; this is why the driver
  accepts either that or the address in the GTT entry.

### Registers the driver touches

Pipe A values; add 0x1000 per pipe (B, C). Universal planes add 0x100 per plane. Rocket Lake has 3 pipes
and 5 universal planes plus a cursor per pipe `[RKL]`. All names are in `drivers/intel/igd_regs.h`.

| Register | Offset | Bits used | Source |
|---|---|---|---|
| PIPE_SRCSZ | 0x6001C | (width - 1) in 28:16, (height - 1) in 12:0 | `[RKL]` |
| PIPE_SCANLINE | 0x70000 | 19:0 (defined, not used) | `[RKL]` |
| TRANS_CONF | 0x70008 | 31 enable, 30 state | `[TGL]` |
| PIPE_FRMCNT | 0x70040 | 32-bit, counts at the start of vertical blank | `[RKL]` |
| PS_CTRL_1/_2 | 0x68180 / 0x68280, pipe B + 0x800 | 31 enable; 27:25 binding (0 = whole pipe, 1-5 = a plane) | `[RKL]` |
| PLANE_CTL | 0x70180 | 31 enable; 27:23 format (01000b = RGB 8:8:8:8); 20 order (0 = B,G,R,X); 12:10 tiling (0 linear); 9 async flip; 8 mirror; 1:0 rotation | `[RKL]` |
| PLANE_STRIDE | 0x70188 | 10:0, linear: units of 64 bytes | `[RKL]` |
| PLANE_POS | 0x7018C | y 28:16, x 12:0 | `[RKL]` |
| PLANE_SIZE | 0x70190 | (height - 1) 28:16, (width - 1) 12:0 | `[RKL]` |
| PLANE_SURF | 0x7019C | 31:12 GTT address; the write arms all plane registers, applied at vertical blank | `[RKL]` |
| PLANE_OFFSET | 0x701A4 | start inside the surface | `[RKL]` |
| PLANE_SURFLIVE | 0x701AC | surface being scanned out now | `[RKL]` |
| PLANE_BUF_CFG | 0x7027C | DBUF blocks: end 26:16, start 10:0 (read only, to find free blocks) | `[RKL]` |
| CUR_CTL | 0x70080 | 5:0 mode: 0 off, 0x27 = 64 x 64 ARGB (premultiplied by software) | `[RKL]` |
| CUR_BASE | 0x70084 | 31:12 GTT address; the write arms the cursor registers | `[RKL]` |
| CUR_POS | 0x70088 | sign and magnitude: x 12:0 + sign bit 15, y 28:16 + sign bit 31 | `[RKL]` |
| CUR_WM_0 | 0x70140 | 31 enable, lines 26:14, blocks 11:0 | `[i915]` |
| CUR_BUF_CFG | 0x7017C | as PLANE_BUF_CFG | `[RKL]` |
| DBUF_CTL_S1 / S2 | 0x45008 / 0x44FE8 | 31 request, 30 state; 2 slices of 1024 blocks | `[TGL]`, block count `[i915]` |
| GFX_MSTR_INTR | 0x190010 | 31 enable, 30 PCU, 29 GU misc, 16 display, 1:0 GT | `[TGL]`, 30 and 29 `[i915]` |
| DISPLAY_INT_CTL | 0x44200 | 31 enable, 16/17/18 pipe A/B/C, 20 port, 21 hot plug, 22 misc, 23 PCH | `[RKL]` |
| DE_PIPE ISR/IMR/IIR/IER | 0x44400/04/08/0C, + 0x10 per pipe | 0 vblank, 3 plane-1 flip done, 31 underrun; IIR is write-1-to-clear and queues two events | `[RKL]` |
| DE_PORT, DE_MISC ISR/IMR/IIR/IER | 0x44440, 0x44460 | switched off only | `[TGL]` |
| DE_HPD, SDE (PCH) ISR/IMR/IIR/IER | 0x44470, 0xC4000 | switched off only | `[i915]` |
| PCU, GU_MISC ISR/IMR/IIR/IER | 0x444E0, 0x444F0 | switched off only | `[i915]` |
| GT interrupt enables and masks | 0x190030-0x190040, 0x190090-0x1900F0 | switched off only | `[i915]` |
| PWR_WELL_CTL1 / 2 | 0x45400 / 0x45404 | state bits 0, 4, 6: power of pipe A, B, C (read only) | `[RKL]`, bit numbers `[i915]` |
| PCI command | config 0x04 | bit 10 INTx disable | PCI |
| GFX_FLSH_CNT | 0x101008 | write 1 after changing GTT entries | `[TGL]` |

### Known but not used by the code

Kept here so the next step does not have to look them up again.

- Timings `[TGL]`: TRANS_HTOTAL 0x60000, HBLANK 0x60004, HSYNC 0x60008, VTOTAL 0x6000C, VBLANK 0x60010,
  VSYNC 0x60014. TRANS_DDI_FUNC_CTL 0x60400: 31 enable, 30:27 port (1 = A, 2 = B, 4 = TC1, 5 = TC2), 26:24
  mode (0 HDMI, 1 DVI, 2 DP SST, 3 MST), 22:20 bits per colour. Useful to log the port; the refresh
  rate is timed by the frame counter instead (`igd_refresh_mhz()`, printed in the `[igd]` start line).
- PLANE_COLOR_CTL 0x701CC (alpha mode in 5:4), PLANE_AUX_DIST 0x701C0, PLANE_WM_1_A_0 0x70240,
  PS_WIN_POS 0x68170, PS_WIN_SZ 0x68174, CUR_FBC_CTL 0x700A0, CUR_WM_TRANS 0x70168, CUR_SURFLIVE 0x700AC.
- Pre-OS setup the firmware is documented to leave `[TGL vol 12]`: 160 DBUF blocks per pipe (PLANE_BUF_CFG
  A = 0x009F0000, B = 0x013F00A0, C = 0x01DF0140), PLANE_WM level 0 = 0x800080A0, one plane per pipe,
  linear or X-tiled, RGB up to 32 bpp, **no cursor**.
- Other DE_PIPE bits: 1 vsync, 7-10 plane GTT fault, 11 cursor GTT fault. 
- Power: DC_STATE_EN 0x45504 (bits 1:0, dynamic DC states; **must stay 0 without the DMC blob**),
  PWR_WELL_CTL1 0x45400 (BIOS), CTL2 0x45404 (driver) `[TGL]` `[RKL]`. Display registers need no forcewake
  `[U]`. The driver does not read DC_STATE_EN yet; the first hardware run should log it.
- Cursor with VT-d: the manual asks for 64 KB alignment of the cursor base plus 2 extra GTT entries. Not
  implemented and not needed: the driver does not start with DMA remapping on.

### Firmware blobs

- **DMC** (`i915/rkl_dmc_ver2_03.bin`): not needed for scan-out. Without it only the deeper display power
  states are lost.
- **GuC / HuC**: i915 disables GuC submission by default on Tiger Lake and Rocket Lake (execlists are used),
  so neither is needed for display or 3D.
- Stages 1 and 2 need **no blob**. If one were ever wanted it would have to ship inside the USB image; the
  licence (linux-firmware `LICENSE.i915`) allows unmodified binary redistribution with its notice and
  forbids reverse engineering.

## 4. Sources and licences

The driver is written from Intel's public manuals; i915's register headers were read to cross-check numbers.
One part follows i915: the list of interrupt sources to switch off and the order of it, the registers marked
`[i915]` for that, and the power well numbers (`drivers/intel/igd_regs.h`, `igd_irq_quiesce()`), all from MIT
files listed in [NOTICE.md](../../NOTICE.md). No code is copied.

**Rule for copying.** A driver may copy parts only from i915 files that carry an MIT licence header (an
`SPDX-License-Identifier: MIT` tag or the MIT text). Whoever copies keeps the file's copyright and licence
notices and records the source path and the Linux version in [NOTICE.md](../../NOTICE.md) (and in
[third-party-notes.md](../project/third-party-notes.md)) in the same commit. Nothing is taken from a GPL-only file.

### Intel manuals

- Rocket Lake: "Volume 2: Command Reference: Registers" (IHD-OS-RKL-Vol 2-7.22) and "Volume 3:
  Configurations" (IHD-OS-RKL-Vol 3-7.22). Rocket Lake has only volumes 1, 2, 3 and 5; there is no display
  engine volume (volume 3 refers to the Xe display overview). Its volume 2 covers PLANE_*, CUR_*, PIPE_*,
  PS_*, the DE_PIPE interrupt registers, DISPLAY_INT_CTL and PWR_WELL_CTL.
- Tiger Lake: "Volume 2c: Command Reference: Registers" parts 1 and 2, "Volume 6: Memory Views", "Volume 12:
  Display Engine". Taken from here because Rocket Lake's manual lacks them: TRANS_CONF, timings,
  TRANS_DDI_FUNC_CTL, GFX_MSTR_INTR, DC_STATE_EN, DBUF_CTL, PCI configuration, the GTT.
- Index: <https://www.intel.com/content/www/us/en/docs/graphics-for-linux/developer-reference/>.
  Mirror of the PDFs used: `https://kiwitree.net/~lina/intel-gfx-docs/prm/rkl/` and `.../prm/tgl/`
  (`intel-gfx-prm-osrc-rkl-vol02-commandreference-registers.pdf`, `...-rkl-vol03-configurations.pdf`,
  `...-tgl-vol-02-c-command-reference-registers-part-1.pdf`, `...-part-2.pdf`,
  `...-tgl-vol06-memory_views-rev2.pdf`, `...-tgl-vol-12-display-engine.pdf`).
  Page numbers were not recorded: search the PDFs by register name.
- Manual licence (printed in Rocket Lake volume 3): software implementations based on the document are
  permitted; the document itself may not be modified; code samples in it are 0BSD.
- Device name: Intel ARK, i5-11400 specifications page (product 212270).

### Linux i915 files read for cross-checking (v6.12, no code copied)

- SPDX MIT: `display/skl_universal_plane_regs.h`, `intel_cursor_regs.h`, `intel_display_reg_defs.h`,
  `skl_watermark_regs.h`, `skl_watermark.c`, `intel_display_limits.h`, `intel_plane_initial.c`,
  `intel_display_irq.c`, `gt/intel_ggtt.c`, `gt/intel_gtt.h`, `gt/intel_gt_regs.h`,
  `gem/i915_gem_stolen.c`.
- No SPDX tag but the MIT text: `i915_reg.h`, `include/drm/intel/i915_pciids.h`, `display/intel_dmc.c`.
- GPL-2.0, facts only: `arch/x86/kernel/early-quirks.c`.

### Other drivers (for reference and licence planning)

| Project | Licence | Rocket Lake? | Notes |
|---|---|---|---|
| Linux i915 | MIT for nearly all of it (of 505 files: 399 SPDX MIT, 93 MIT text without SPDX, 10 GPL-2.0: ACPI glue, trace files, build files) | yes, full mode set | display part about 345 files, roughly 200k lines (estimate). The MIT parts may be reused with attribution; the GPL-2.0 files may not |
| Fuchsia `intel-display` | BSD-style | no (Skylake, Kaby Lake, Tiger Lake) | written from the manuals; 31,416 lines without tests. Best permissive reference for a later full mode set |
| Haiku `intel_extreme` | MIT | no (Tiger Lake ids only) | hybrid: relies on the firmware's pipe setup for Gen11+ |
| Managarm `lil` | BSD-2-Clause | no (Tiger Lake / Rocket Lake "not yet implemented") | |
| Managarm `drivers/gfx/intel` | MIT | no (G45 only) | |
| Redox Intel driver | MIT project-wide (`[U]` for the file) | Tiger Lake and Kaby Lake | native mode setting, announced Dec 2025 |
| SerenityOS | BSD-2-Clause | no (2007 G35 only) | removed in Oct 2025 |
| coreboot libgfxinit | GPL-2.0-or-later, Ada/SPARK | no (up to Tiger Lake / Alder Lake-P) | 30,478 lines; not usable under MIT |
| Genode | display: ported i915; GPU multiplexer: AGPLv3 + linking exception | "GEN8-12", render side only | |
| FreeBSD drm-kmod, OpenBSD inteldrm | ports of i915 (MIT headers kept) | yes (OpenBSD lists 4C8B) | |

Finding: no small operating system has a native Rocket Lake display driver today; the closest are Tiger
Lake drivers (same engine, different ids, PLLs and ports).

The system, `drivers/` included, is under the GNU AGPL version 3 or later ([licensing.md](../project/licensing.md)); MIT parts
may be included in it with their notices, and `NOTICE.md` lists them.

## 5. What a PC platform must provide

The driver is built by PC platforms only (`SOC_SRCS += drivers/intel/igd.c drivers/intel/igd_c3os.c
drivers/video/bootfb.c`); no platform in the tree does that yet. A build for the
[register dump](#8-register-dump) (`IGD_DUMP=1`) contains the dump **in place of** the driver
(`soc/qemu-pc/soc.mk`, which refuses the switches that would add the driver).

A platform without its own `bootfb_display_open()` also lists `drivers/video/bootfb.c`, outside the `ifeq`;
one that has it must not (two definitions do not link). `drivers/iommu.c` is in every build already.

Three things keep the writing driver out of a dump build: `igd.c` and `igd_c3os.c` stop the compilation when
`IGD_DUMP` is set, both they and the dump define `intel_igd_open()` so they do not link together, and
`igd_dump.c` cannot use a function that writes (`#pragma GCC poison`).

| Needed | From | State in this tree |
|---|---|---|
| `platform_boot_fb()` filled from UEFI GOP, with the owning PCI device if possible | UEFI loader and platform | **missing**: declared in `include/bootfb.h`, implemented by no platform. Blocks stages 1 and 2 on the PC |
| `iommu_translation()` ([DMA remapping](#dma-remapping-vt-d)) | the PC platform (ACPI `DMAR` table) | present in builds with `IGD=1` or `IGD_RENDER=1` |
| `arch_map_io(phys, size, IO_UNCACHED / IO_WRITE_COMBINE)` | `include/hal.h` | declared. Whether write-combining is effective on the PC is unchecked: uncached aperture writes are slow but correct |
| `pci_at`, `pci_cfg_r16`, `pci_enable`, `pci_map_bar`, `screen_alloc` | `drivers/pci.c`, `kernel/screenmem.c` | present |
| `pci_irq_request()` | `drivers/pci.c` + platform | present; used only with `IGD_USE_IRQ=1`; without it, or where the platform routes no interrupt, the driver **polls the frame counter** |
| Stolen memory and the framebuffer kept out of the allocator | UEFI memory map handling | comes with the UEFI loader |
| A way to read the log of a run | the screen, then SSH | needs a network driver for the PC's card (and USB input to use the machine) |

## 6. Preparing the PC

Board: MSI MAG B560 TORPEDO (model number MS-7D15 `[U]`). Source for the BIOS items: MSI "Intel 500 series
BIOS User Guide" v1.0 (2021/01), which is generic to the series; behaviour and defaults on this exact board
and BIOS version are `[U]`. Outputs on the board: one HDMI 2.0b and one DisplayPort 1.4, both "available
only on processors featuring integrated graphics".

**The plan for the real machine:** boot MeoOS from a USB stick, read the log on the screen, and reach the
machine over SSH once its network works. Passing the GPU through to a virtual machine under Linux (VFIO) is
only a fallback, if the first route is blocked.

**Safety rules for every run:** boot from a USB stick only; nothing writes to an internal drive (MeoOS has
no driver for them yet, and none may be added for these runs); no firmware blob is needed.

BIOS steps (the RTX 3070 Ti may stay installed):

1. `SETTINGS > Advanced > Integrated Graphics Configuration` (shown only with a processor that has
   integrated graphics).
2. Set **Initiate Graphic Adapter = IGD**. The firmware then lights the motherboard output, so the boot
   framebuffer belongs to `00:02.0`. This is the setting the driver needs.
3. Plug the monitor into the **motherboard** HDMI or DisplayPort.
4. Boot mode **UEFI** (`BIOS CSM/UEFI Mode`; UEFI is the default). That 11th-generation integrated graphics
   have no legacy video BIOS at all is `[U]`; UEFI is required for the GOP hand-over in any case.
5. **Secure Boot off** (the MeoOS loader is not signed).
6. **VT-d off**, if the BIOS has such a setting. MeoOS has no IOMMU support. Where there is no setting, leave it:
   the driver starts only if the platform reports that the firmware left
   [DMA remapping](#dma-remapping-vt-d) off.
7. Leave "Above 4G memory / Crypto Currency mining" and Re-Size BAR as they are for the first run. The amd64
   port now maps device memory above 4 GB; if the driver still logs "cannot map the registers or the
   aperture", turn both off and retry. Their defaults on this board are `[U]`.

Alternatives:

- Keep `Initiate Graphic Adapter = PEG` and set `IGD Multi-Monitor = Enabled`: the iGPU then exists as
  `00:02.0`, but the boot screen is on the NVIDIA card. The driver declines (correctly) and MeoOS stays on
  the NVIDIA card's firmware framebuffer. Useful for testing stage 1 and the refusal path.
- Remove the RTX card: the iGPU is then the only adapter.

"Integrated Graphics Share Memory" sets the stolen memory size; any value that the firmware accepts works,
since the driver allocates its own buffers from normal RAM. Its default is `[U]`.

## 7. Bring-up order

One change per boot, each with a log line to compare against. Record the `[igd]` line and a photo of the
screen each time.

| Step | Build | Pass when | If it fails |
|---|---|---|---|
| 0 | amd64 + UEFI loader, booted from USB, without `drivers/intel/` | desktop on the firmware framebuffer ("boot framebuffer") at the monitor's native size | fix the hand-over first; nothing Intel-specific yet |
| 1 | add the driver, all switches 0 (no interrupt) | log `[igd] 4c8b pipe X: WxH, one buffer, software cursor, vsync by polling`; picture unchanged | the refusal text names the failed check; add a temporary dump of PLANE_CTL, PLANE_SURF, PIPE_SRC, the GTT entry, BAR2 and the boot framebuffer address. Also log DC_STATE_EN, TRANS_DDI_FUNC_CTL and the timings once |
| 2 | same | `wait_vsync()` returns true about 60 times a second (frame counter polling) | check PIPE_FRMCNT moves; DC states |
| 3 | `IGD_USE_IRQ=1` (best with APIC/ACPI or MSI in the amd64 port) | log says `vsync by interrupt`; same rate; no interrupt storm | the driver falls back to polling by itself and logs why; build without the switch again |
| 4 | `IGD_USE_CURSOR=1` (the compositor already uses the cursor calls) | cursor visible and moves, no flicker or underrun (`IGD_EV_UNDERRUN`) | adjust the cursor's DBUF blocks / watermark; these values are our own guess |
| 5 | `screenflip test`, then `screenflip on` | torn bars without flips, whole bars with them; no missed vertical blank; the desktop without tearing once the display server uses `try_present()` | the refusal or the lost flip is printed and logged; `screenflip off`, or a restart |

Step 1 also needs the platform's `iommu_translation()`. If it logs that DMA remapping is on, the firmware
handed over with VT-d active: there is nothing to change in the driver.

With the default switches, steps 1-2 write no GPU register: the core only reads, and the glue only calls
`pci_enable_memory()` (memory decoding, which the firmware has already switched on) and sets
"INTx disable" in the PCI command register.

## 8. Register dump

For the first boot on the PC, before the driver takes over anything: build with `IGD_DUMP=1`. The firmware's
screen stays in use (the desktop runs on the boot framebuffer as in step 0), and a task logs what the GPU holds.

The log also says what `iommu_translation()` answers for `00:02.0`
([DMA remapping](#dma-remapping-vt-d)): the value the driver would decide on.

### What it promises

- **Nothing is written**: no register, no GTT entry, no PCI configuration register. It does not enable memory
  space or bus mastering, does not size BARs (that writes them; BAR0 is mapped as the 16 MB it is) and takes no
  forcewake, so render engine registers are left out.
- **Only powered registers are read.** The pipe registers are read when the pipe's power well reports on (pipe
  A: well 1, B: well 3, C: well 4 `[i915]`; Rocket Lake has no well 2); otherwise the pipe is skipped.
- Any Intel GPU at `00:02.0` is looked at. Of one the driver does not list, registers are read only when the
  firmware's screen is on it, and less of them, by the high byte of its id (`kind_of()` in `igd_dump.c`):
  5th generation and newer, pipe A, its first plane and cursor and the GTT entries under the screen; 2nd to 4th
  generation and Ironlake, the same registers without the GTT (only the lower 2 MB of BAR0 are mapped); Atoms with
  their display elsewhere and older chips, PCI configuration only. A family that is not named there is taken for a
  newer one. Only the `4C8B` path has run on hardware.
- The build has no code that writes to the chip: `IGD_DUMP=1` is refused with `IGD=1`, `IGD_RENDER=1`,
  `IGD_AUDIO=1` or `AUDIO=1`. The PCI code treats `00:02.0` as every device: it may set "INTx disable" in its
  command register where another device shares its interrupt line.
- With memory space off, a power
  state other than D0 or a BAR0 that is not assigned, only PCI configuration is logged.

### How to run

1. Build the PC image with `IGD_DUMP=1` **into its own build directory** (`make` does not rebuild objects when
   only a flag changes).
2. The boot stick must have the kernel log file: the dump is far longer than the log ring in memory (256 KB), so
   only a log that is saved while the dump runs keeps all of it.
3. Boot, wait two minutes (the dump starts after 5 s and pauses 1.5 s after each step), shut down, and read the
   log file on another computer. Search for `[igd-dump]`.

The times can be changed with `-DIGD_DUMP_START_MS=` and `-DIGD_DUMP_STEP_MS=`; a pause under the log saver's
period (about one second) loses the point of it.

### How to read the log

| Line | Meaning |
|---|---|
| `step N: read ...` | about to read these registers. **If the log ends here, or here and the machine is frozen, this read hung it** |
| `NAME [0x70180] = 0x...` | a register, by name and offset (section 3) |
| `skipped ...: ...` | left alone, and why |
| `DMA remapping (VT-d) for 00:02.0: off / on / unknown` | the driver starts only on `off`. `unknown`: the platform has no hook yet, or cannot tell |
| `boot framebuffer ... = BAR2 + PLANE_SURF` / `= the memory behind PLANE_SURF` / `MATCHES NEITHER` | open question 1; the last one means the driver would refuse the screen |
| `same geometry` / `DIFFERENT geometry` | the plane's size and stride against what the platform reported |
| `N of M entries present; physically contiguous for the first K` | the GTT entries that cover the firmware's framebuffer |
| the four entries after the surface | open question 3: whether the range the driver would use is free |
| `done: N steps, K parts skipped` | the dump ran to its end |

What the values answer: `TRANS_CONF`, `PLANE_CTL` and `PLANE_SURF` show which pipe and plane the firmware
lit; `TRANS_DDI_FUNC_CTL` the port; the timings the refresh rate; `DC_STATE_EN` should be 0 (open question
2); `PIPE_FRMCNT` and `PIPE_SCANLINE` are non-zero on a running pipe.

## 9. Risks and what stays untested until hardware

What is tested where:

| Area | Host tests (`make -C tests/host`) | QEMU | Only on the PC |
|---|---|---|---|
| `display_copy_rects`, plain framebuffer (XRGB, XBGR), backend selection | `display_test`, 19 checks | ramfb backend on ARM64: the desktop boots | |
| Boot framebuffer backend (`bootfb.c`) | `glue_test`; `check-kernel`, both architectures | not yet: needs a platform that fills `boot_fb` (QEMU + OVMF once the UEFI loader exists) | real GOP hand-over |
| Intel core logic and register write order: take-over checks and refusals, the global GTT rule with noise and failures, buffer ages and flips, a lost flip, the test's use of the buffers, release, cursor DBUF search, premultiply, cursor moves, interrupt quiesce/enable/handle, unknown sources and storms | `igd_test`, 209 checks against a mock | **not possible**: QEMU emulates no Intel Gen12 GPU | that the hardware agrees with the mock |
| Register dump (`igd_dump.c`) | `dump_test`, linked without the driver: the registers are read-only memory, so a write or a read of an unpowered pipe fails the test; `check-dump`: the object file refers to nothing that writes | no | every value, and that no read hangs |
| Intel glue (`igd_c3os.c`) and the take-over from the early display | `glue_test`: 49 checks as shipped, 69 with interrupts, flips and cursor, 4 on a platform without iommu_translation(); DMA remapping on or unknown must leave the device unwritten | no | that PCI, the BARs and the interrupt behave |
| `gui/splash.c` calling `display_open_native()` | `splash_test`: the early display's buffer and pointers are dropped | the desktop boots (no native driver linked) | the take-over on screen |

Open questions the PC must answer:

1. Is the GOP framebuffer address `BAR2 + PLANE_SURF`, or the stolen-memory address behind it? (Both are
   accepted; neither is confirmed.)
2. Which pipe and port does the firmware use, and does it leave DC_STATE_EN at 0? With DC states on and no
   DMC blob the screen could misbehave; the driver does not check this yet.
3. Is the GTT range directly above the firmware's framebuffer free? i915 takes over the whole GTT; this
   driver assumes the firmware mapped nothing above its framebuffer that is still in use.
4. Cursor: are 32 DBUF blocks and a watermark of 2 lines / 8 blocks enough? The minimum is not documented in
   what was read.
5. Flip timing: does `PLANE_SURFLIVE` behave as modelled, and are 8 scratch entries after each buffer enough for
   what the display engine reads past a surface?
6. Interrupt delivery: MSI capability offset on Rocket Lake, INTx routing on this board. Does the firmware
   leave any interrupt source enabled?
7. Does the firmware place BAR0/BAR2 above 4 GB on this board, and is `IO_WRITE_COMBINE` effective?
8. Does the firmware use a pipe scaler (a non-native boot mode)? The driver notes it but has never seen it.

Known limits by design: no resolution change, no hot-plug, one screen, no suspend/resume of the display, no
start with DMA remapping on, screen stays dark if the firmware did not light it on the iGPU.

## 10. Commands

```
# host tests (logic, no hardware) and the kernel-side compile check for both architectures
make -C tests/host OUT=$PWD/build-hosttests
make -C tests/host check-kernel

# the desktop boots on ARM64 QEMU (ramfb backend)
make SOC=qemu-virt BUILD=build-intelgpu
tools/gui-headless-test.py build-intelgpu --display
```

`check-kernel` needs `aarch64-elf-gcc` and `x86_64-elf-gcc`. On macOS the host tests may need
`SDKROOT` set to the macOS SDK path.

## 11. HDMI sound

The graphics side of sound over HDMI: it lets the samples of the HD Audio controller's display codec into the picture
signal. The codec's side, the stream and the choice of output are the sound driver's
([audio-design.md](../system/audio-design.md#hdmi-and-displayport)). **Heard on the tried PC**: Rocket Lake, an HDMI monitor on
DDI B at 1920x1080.

| File | What it does |
|---|---|
| `include/igd_audio.h` | `igd_audio_connected()`, `igd_audio_info()`, `igd_audio_enable(rate)`, `igd_audio_disable()`, `igd_audio_halt()` |
| `drivers/intel/hdmi_audio.c` | the core: checks, EDID over GMBUS, enable and disable, register log |
| `drivers/intel/eld.c` | EDID to ELD (no hardware) |
| `drivers/intel/hdmi_audio_c3os.c` | maps BAR0 (configuration reads only), locking, the command `hdmiaudio` |
| `drivers/intel/hdmi_audio_regs.h` | every register it looks at |
| `tests/host/hdmi_audio_test.c` | `make -C tests/host`: writes and their order, restore, refusals, the kept answer |

**Build.** `IGD_AUDIO=1` (amd64, `soc/qemu-pc`), on by default in a `pc-image`; `IGD_AUDIO=` turns it off. It needs
neither `IGD=1` nor `IGD_RENDER`; a register dump build refuses it. Nothing runs at boot.

**Life.** Nothing is asked of the user. The sound driver calls `igd_audio_enable()` when the monitor becomes the
output of a stream and `igd_audio_disable()` when it stops being it, as often as the user switches; each takes a few
registers and up to two screen frames. A power-off or a restart resets the whole machine. Before a `kexec`
`igd_audio_halt()` does the disable without a lock or a sleep; **its caller is the sound driver's stop hook**
(`drivers/hda.c`).

**The monitor** is read over GMBUS once and remembered. `igd_audio_connected()` answers from two registers, without
the DDC bus and without a lock, and is what to poll: `SDEISR` (0xC4000) bit 17, the live state of DDI B's hot-plug pin
on this chip with its Tiger Lake class chipset (i915 v6.12, `lpt_digital_port_connected()`, `rkl_hpd_pin()`,
`SDE_DDI_HOTPLUG_ICP(HPD_PORT_B)`). A clear bit counts as "unplugged" only where `SHOTPLUG_CTL_DDI` (0xC4030) has
detection on for the port; i915 turns it on, this driver writes neither register, and what the firmware of the PC left
there has not been read (`hdmiaudio` shows it). Where it says nothing, the monitor read first stays until the pixel
clock or the transcoder changes. A monitor swapped faster than anybody asks is not noticed either.

`igd_audio_info()` reads the EDID again only when the connection has been away, or the output changed. A failed read
is tried again 2, 3, 5, 10, 20 and 20 s after the one before (a monitor may wake slowly), then no more until a replug
or another output; a try is made only when the sound driver asks. One reading gives up after 200 ms, and after the
first millisecond of a wait it sleeps between looks.

**`hdmiaudio`** (root) logs the registers, whether sound could be turned on and the last monitor read. It writes
nothing.

**Refused**, with one log line (said once, however often asked) and without a write; the sound stays on the jacks:
audio power well (well 3) off; display power saving states on; no enabled transcoder driving HDMI (not DVI, not
DisplayPort) on DDI B at 8 bits per colour; CD clock under 192 MHz; a pixel clock the audio unit has no value for
(25.175 to 148.5 MHz are taken; faster needs HDMI 2.0 and fixed N values); a sample rate other than 48 kHz; a DDC bus
in the middle of a transfer. A machine without the one GPU this knows (8086:4C8B in D0 with memory decoding on) gets
an error and no line.

**Pixel clock without a mode set.** At 8 bits per colour it is the clock of the port: `DPCLKA_CFGCR0` names the PLL
of DDI B, and its `CFGCR0` and `CFGCR1` give DCO / (P * K * Q * 5), with the reference clock from `DSSM`
(`intel_dpll_mgr.c`). The CD clock is read the same way (`intel_cdclk.c`).

**Every register written** (through one filter that refuses any other address)

| Register | Address | When | Value |
|---|---|---|---|
| `GMBUS0` | 0xC5100 | each EDID block | 2 (pins of DDI B, 100 kHz), then 0 |
| `GMBUS1` | 0xC5104 | each EDID block | index read of 128 bytes from 0x50, then stop; after an error `SW_CLR_INT`, then 0 |
| `AUD_FREQ_CNTRL` | 0x65900 | enable | only if it holds 0x9010: 0x8010, as i915 does |
| `AUD_PIN_BUF_CTL` | 0x48414 | enable | bit 31 (pin buffers) |
| `AUD_PIN_ELD_CP_VLD` | 0x650C0 | enable | this transcoder's output enable (presence detect) set, ELD valid cleared |
| `AUD_CONFIG` | 0x65000 + 0x100 t | enable | pixel clock code (9 = 148.5 MHz); N programming and N value index cleared: N and CTS automatic |
| `AUD_M_CTS_ENABLE` | 0x65028 + 0x100 t | enable | M programming and M value index cleared |

A register that already holds its value is not written. Disable puts back what was found, presence detect first, then
two vertical blanks, then the rest; so does a failed enable. No power well, clock, voltage, PLL, port or mode
register is written, and no PCI configuration. Until sound has been on and off once, each write is logged before it is
made.

**Where it differs from a full i915.** The ELD is not written to the hardware buffer and ELD valid stays 0: i915
v6.12 does not either (`intel_audio.c`, `hsw_audio_codec_enable()`), it hands the ELD to the sound driver, which is
what `igd_audio_info()` does. No codec wake signal (`AUD_CHICKENBIT` bit 15): the controller is out of reset from
boot and had found the display codec on the PC. `AUD_TS_CDCLK_M/N` do not exist before display version 13. The HDMI
audio InfoFrame is sent by the codec.
