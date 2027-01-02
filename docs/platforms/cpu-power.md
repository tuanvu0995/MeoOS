# Processor clock, idle and energy

How fast the cores run, how an idle core waits and how much energy the package has used. One front for every
architecture, backends per chip family. The Intel backends of the PC and what the log says there are in
[pc-boot.md](pc-boot.md#processor-clock).

## The front

`kernel/cpupower.c` (built on amd64 and arm64 alike, interface in `include/cpupower.h`) holds what does not depend
on the chip:

- the choice: on the boot core it probes the platform's backends once, takes the first of each kind that fits and
  sets up only that one; the others are never run;
- the governor: for a backend that leaves the clock to the system, every 20 ms from each core's timer interrupt,
  the share of the period the core was busy (`smp_cpu_times()`) gives a performance level: from 80 % up the
  highest, below that the same share of the range from lowest to base, rounded up (`perf_for_load()` in
  `kernel/cpupolicy.c`, `tests/host/cpupolicy_test.c`). Only a change is written. An idle core has no tick, so it
  keeps its last level while it waits;
- the idle policy and the setting `cpu.idle` (below);
- the package energy count, read on core 0 at least once a second, and `/proc/power`;
- the `[cpu]` lines of the log.

Levels are abstract units the backend defines (an Intel ratio, an AMD P-state, a CPPC performance value); the
front only orders them. A platform offers its backends with `platform_cpu_power()`; the front's weak default
offers none (arm64 today), and then the clock stays as the firmware left it and idle cores use `arch_idle()`.

| Kind | Ops | Called |
|---|---|---|
| clock | `struct cpu_perf_ops { name, probe(), start(core, &range), set_perf(level) }` | `probe` on the boot core once; `start` by each core at boot, filling in lowest, base and highest; `set_perf` from the calling core's timer interrupt. `set_perf` NULL: the hardware governs and the front only starts it |
| deep idle | `struct cpu_idle_ops { name, probe(what, max, &tried), enter() }` | `probe` once: can it be used, what it asks for, and whether it has been tried on this kind of processor; `enter` by the idle task with interrupts on |
| energy | `struct cpu_energy_ops { name, probe(), read_uj() }` | `read_uj`: microjoules since probe, kept across counter wraps by the backend |

Backends of the PC today: `intel_hwp`, `intel_eist` (clock), `intel_mwait` (idle), `intel_rapl` (energy), in
`soc/qemu-pc/`. How later ones fit, none written yet:

| Later backend | Ops | probe | start / range | set_perf, enter, read_uj |
|---|---|---|---|---|
| AMD CPPC (Zen 2 and later) | clock | CPUID 0x80000008 EBX bit 27 | `MSR_AMD_CPPC_ENABLE` (`0xC00102B1`), range from `MSR_AMD_CPPC_CAP1` (`0xC00102B0`) | NULL with autonomous mode (min/max in `MSR_AMD_CPPC_REQ`, `0xC00102B3`), like HWP; or the desired field of that MSR |
| AMD P-states | clock | CPUID 0x80000007 EDX bit 7 | P-state limits from `0xC0010061`, P-state definitions `0xC0010064`+ read only | P-state number into `0xC0010062`; level = highest P-state number minus the P-state |
| AMD MWAIT | deep idle | CPUID 5 as on Intel, AMD's hints (C1 only on most; deeper states through the ACPI `_CST` I/O ports) | | `monitor`/`mwait` |
| AMD RAPL (Zen) | energy | CPUID 0x80000007 EDX bit 14 | unit `0xC0010299` | counter `0xC001029B` |
| ARM64 WFI | none needed | | | the plain wait, `arch_idle()` |
| ARM64 PSCI | deep idle | PSCI version and `PSCI_FEATURES(CPU_SUSPEND)`; states from the ACPI `_LPI` or the device tree `idle-states` | | `CPU_SUSPEND` with the chosen power state |
| ARM64 ACPI CPPC or SCMI | clock | the `_CPC` object, or the SCMI performance protocol | CPPC lowest/nominal/highest, or the SCMI level list | the desired performance register, or `PERFORMANCE_LEVEL_SET` |
| ARM64 SCMI sensor | energy | an SCMI sensor of type energy | | the sensor reading |

## Deep idle and `cpu.idle`

On a laptop the cores wait most of the time, and how they wait counts for more battery than the clock: a plain wait
(`hlt`, `wfi`) keeps the package out of its deep C-states. The front uses the idle backend when `cpu.idle` and what
the probe said allow it (`idle_deep()`, `tests/host/cpupolicy_test.c`):

| `cpu.idle` | Idle cores |
|---|---|
| `auto` (unset) | the backend where it has been tried on this kind of processor, else the plain wait |
| `deep` | the backend wherever it can be used |
| `light` | always the plain wait |

`settings set cpu.idle deep` takes effect at once; the log says what is used (`[cpu] idle: ...`). The shutdown and
halt loops keep the plain wait.

## Package energy

`/proc/power` gives the clock and idle way and, where the package energy can be read, `package_energy_uj` and
`energy_at_us` (when it was read). Two reads some time apart give the average power: the energy difference over the
time difference. For example, idle for one minute:

```
cat /proc/power; sleep 60; cat /proc/power
```

(uj difference) / (us difference) is the package power in watts. Comparing `cpu.idle light` with `deep` this way
shows what deep idle saves.
