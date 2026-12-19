<p align="center">
  <img src="assets/ihc-icon-256.png" width="160" alt="IntelHybridCores logo">
</p>

# IntelHybridCores

**Real P-cores and E-cores on Intel macOS (Alder Lake / Raptor Lake)**

Intel macOS never ran on a hybrid Mac, so it treats every core of an Alder Lake or Raptor Lake chip as equal: background work competes with the foreground app for the P-cores, and no tool shows which cores are the efficiency ones. Yet the Intel kernel already carries, unused, most of what Apple Silicon relies on to tell cores apart. IntelHybridCores is a [Lilu](https://github.com/acidanthera/Lilu) plugin that fills those pieces in.

| What | Result |
|---|---|
| QoS scheduling | Background work (Spotlight, Time Machine, photo analysis) on E-cores; foreground on P-cores |
| `hw.nperflevels` / `hw.perflevel0/1` | `2` / "Performance" and "Efficiency", with real core counts and caches |
| Activity Monitor → CPU History | "Core 1 — Performance" … "Core 13 — Efficiency" |
| P-core HyperThreading | Foreground avoids the sibling thread of a busy P-core (like Linux ITMT) |
| `hw.physicalcpu` / System Information | Real core count (10 instead of 16) and "Hyper-Threading: Enabled" |
| Battery ↔ AC | Mode switches by itself (e.g. 4 on battery, 2 on AC) |

## Tested device

| | |
|---|---|
| Laptop | MSI Katana 15 B13VFK (MS-1585) |
| CPU | Intel Core i7-13620H — 6 P-cores + 4 E-cores, 10 cores / 16 threads |
| Memory | 16 GB DDR5-5200 |
| GPU | NVIDIA GeForce RTX 4060 Laptop GPU, 8 GB |
| Storage | 1 TB Samsung MZVL41T0HBLB NVMe SSD |
| Display | 1920 × 1080, 144 Hz |
| OS | macOS 26.7.3 (25G342), SMBIOS MacBookPro16,2 |

> **Warning:** kernel offsets come from xnu-12377 and were checked on **macOS 26.7.3 (25G342)** on the tested i7-13620H (6P + 4E). Each hook is installed only if the kernel instructions match byte for byte; on another macOS version, whatever does not match stays off (see `sysctl debug.hc_log`). Use at your own risk, with a rescue USB at hand.

## Results (i7-13620H, MSI Katana 15 B13VFK, macOS 26.7.3)

Usage per core type, measured with [`tools/cpuuse.c`](tools/cpuuse.c) (100% = one core fully busy), idle Mac on AC:

| Scenario | Without IntelHybridCores (P/E) | Mode 2 (P/E) | Mode 4 (P/E) |
|---|---|---|---|
| 4 background loops | 512% / 30% | 141% / 358% | 95% / 400% |
| 8 background loops | 794% / 147% | 522% / 388% | 95% / 400% |
| 4 foreground + 8 background | 982% / 316% | 912% / 374% | 544% / 400% |
| 1 foreground loop | 194% / 0% | 250% / 2% | 192% / 3% |

Without IntelHybridCores the kernel picks the lowest-numbered idle CPU, which is always a P-core; the E-cores barely work.

Power with 8 background loops for 20 s (CPU package):

| | AC | Battery | Work per joule |
|---|---|---|---|
| Mode 2 | 52 W | 30 W | baseline |
| Mode 4 | 27 W | 18 W | ~30% lower |

Mode 4 halves package power under heavy background load (less heat and fan noise, P-cores free), but background work takes longer and uses slightly more energy overall: Intel E-cores at turbo are not nearly as efficient as Apple's. Idle, both modes are equal (~9.5 W on battery).

The usage table and the topology checks can be regenerated on a live machine with `tools/bench.sh` (all five modes, plus a synthetic compile) and `tools/verify-topology.sh`; the last run is in [`docs/benchmarks.md`](docs/benchmarks.md). `tools/bench-tput.sh [jobs] [work] [rounds]` measures `debug.hc_tput` the same way and leaves it off.

## Modes

`sysctl debug.hc_mode=N` changes it live; boot-arg `hcmode=N` sets the boot mode (default **2**).

| Mode | Effect |
|---|---|
| 0 | off |
| 1 | background and maintenance prefer E-cores |
| 2 | 1 + everything else prefers P-cores; background work on a P-core moves when an E-core is idle |
| 3 | 2 + `utility` (downloads, exports) prefers E-cores |
| 4 | 3 + background **only** on E-cores, as on Apple Silicon |

Real-time threads (audio, video) are never touched. A background thread promoted above priority 20 (holding a lock a foreground app waits on) escapes mode 4, so that app does not stall. `hcboost=N` adds a second, rate-based guard: when the strict paths act more than N times in a 100 ms window, mode 4 answers like mode 3 until the window ends, so a contention storm cannot keep the strict paths busy non-stop. `boost` in `debug.hc_stat` counts those fallbacks; the guard is off unless the argument or `debug.hc_boost` is set.

**Battery ↔ AC:** boot-arg `hcpower=B,A` (e.g. `hcpower=4,2`) uses mode B on battery and A on AC; `sysctl debug.hc_power="4,2"` turns it on at runtime and `"0"` off. The mode changes only when the source changes, so a manual `debug.hc_mode` stays until the next plug/unplug. If mode 4 is not available it falls back to 3.

**HyperThreading:** on by default; `sysctl debug.hc_smt=0/1` at runtime, boot-arg `-hcsmtoff` at boot.

**Throughput (`-hctput`, `sysctl debug.hc_tput=1`, off by default):** foreground takes idle P-primaries first, then every E-core, and only then the P-core HyperThreading siblings. Heavily threaded batch work (compiles, renders) uses all ten physical cores before HT; a lone thread still lands on a P-core. Ported from upstream 0.3.0.

**Core totals** (`sysctl debug.hc_perf`, boot-arg `hcperf=N`):

| Value | `hw.perflevel` and labels | `hw.physicalcpu(_max)` | `machdep.cpu.core_count` / `cores_per_package` / `logical_per_package` |
|---|---|---|---|
| 0 | kernel's | kernel's | kernel's |
| 1 | fixed | real cores | real cores / threads |
| **2** (default) | fixed | real cores | kernel's |
| 3 | fixed | kernel's | real cores / threads |

The default is 2 because of About This Mac (see Pitfalls).

Package power limit (upstream 0.4.x, off by default): many laptop BIOSes pin the MMIO copy of the package PL1 (`MCHBAR + 0x59A0`) to the TDP, so a profile that writes only the MSR changes nothing. `hcpl1=B,A` (for example `hcpl1=0,msr` or `hcpl1=55,157`) raises that MMIO PL1 on battery and on AC; `sysctl debug.hc_pl1` changes it at runtime and `"off"` restores the BIOS value. It writes only the PL1 field and its enable bit, never the MSR from that path, PL2, the time windows or a locked register. `debug.hc_pl1_info` shows both copies, the effective limit, the lock bits and the TDP. When it is on, `hcprofile` leaves the package limits to it.

Other boot-args: `-hcoff` (all off), `-hcschedoff` (no scheduler hooks), `-hcperfoff` (no `hw.perflevel`, totals or labels), `-hcresolve` (resolve the scheduler offsets from signatures even when the built-in table already matches), `-hcforce` (keep the table offsets even when the signature check fails), `hchwp=P,E` (0–255, off by default) for the HWP energy-performance preference with `-hchwpenable` to turn HWP on when the firmware left it off, `hcprofile=N` (0 normal, 1 boost, 2 safeguard, -1 off at runtime; sysctl `debug.hc_profile`) for the power profiles, and `hcthermal=hot,cool` (e.g. `hcthermal=90,80`) for the thermal hysteresis.

## Install

1. Requirements: Lilu 1.6.4 or newer; a hybrid CPU; **CpuTopologyRebuild disabled or with `ctrsmt=off`** (only `off`: neither its default mode nor `ctrsmt=full` works). In those, E-cores become SMT siblings of the P-cores and the preference stops working (IntelHybridCores detects this and skips the scheduler part; `debug.hc_stat` shows `state 6`).
2. Copy `IntelHybridCores.kext` to `EFI/OC/Kexts` and add it to `Kernel → Add` after Lilu.
3. Reboot and check:

```bash
sysctl debug.hc_stat debug.hc_log hw.nperflevels hw.perflevel1.name hw.physicalcpu debug.hc_smt debug.hc_power
```

`state 1` = scheduler hooked; `strict-ok` = mode 4 available; `smt` = HyperThreading handled; `auto` = battery/AC switching on. The counters show how many choices went to the requested type (`bg E/P`, `fg P/E`) and, for foreground on P-cores, how many went to a primary thread (`smt prim`), to a secondary whose sibling was idle (`sec-free`) or busy (`sec-cont`).

Scripted install from the repository root:

```bash
sudo ./install.sh "/Volumes/NO NAME"          # kext -> ESP, backup + checksum + config check
sudo ./install.sh --help                      # usage and auto-detect behaviour
sudo tools/install-esp.sh                     # mount disk0s1, install, verify, unmount
sudo tools/install-persist.sh 2 "4,2" 1 2048  # optional boot-time settings daemon
```

`install.sh` does not edit `config.plist`; it backs up the old file, copies the kext with `ditto`, verifies
version/checksum and warns if `IntelHybridCores.kext` is missing from `Kernel > Add`. Backups go to
`~/esp-backup-ihc-<date>/`.

`debug.hc_kver` reports the loaded version and whether each scheduler offset came from the built-in table or from the signature scan; `debug.hc_selftest` re-checks every installed offset against the kernel bytes (`ok … off sig` means the signature resolution and the table agree).

Writing to `debug.hc_stat` zeroes the counters (`sysctl debug.hc_stat=0`), which is how to measure one workload. `sysctl debug.hc_stat=120` also samples how many P and E cores are busy every 10 ms for 120 s and appends an `occ` field (average busy P-cores, P-cores with both HT threads busy, busy E-cores). Nothing samples unless asked. `debug.hc_kver` and `tools/check-layout.py` show whether the offsets still match the running kernel. `debug.hc_boost` sets the mode 4 guard threshold at runtime. Settings such as `hc_mode`, `hc_power`, `hc_smt`, `hc_perf` and `hc_boost` can also be stored in `/Library/Application Support/IntelHybridCores/settings.plist` (see `tools/install-persist.sh` and `tools/hc-persist.sh`) so they are applied again after a reboot.

Reference binary 0.8.0 (tested on macOS 26.7.3 / 25G342): [`dist/`](dist). What changed since 0.7.0 is in [`CHANGELOG.md`](CHANGELOG.md). Version 0.1.0 (without HyperThreading, totals or `hcpower`) is in the git history. To build: `DEPS=/folder/with/MacKernelSDK+Lilu.kext bash build.sh`.

## How it works (and how to port it to another version)

Everything is in [`src/IntelHybridCores.cpp`](src/IntelHybridCores.cpp). xnu source references: [apple-oss-distributions/xnu](https://github.com/apple-oss-distributions/xnu), tag `xnu-12377.121.6`.

### 1. Core type
CPUID `0x1A` on every CPU (`mp_rendezvous_no_intrs`): `0x40` = Core (P), `0x20` = Atom (E). CPUID `0xB` gives the x2APIC id (physical core) and CPUID `4` the caches and how many CPUs share the L2.

### 2. Scheduler
The Intel scheduler is `dualq`, which uses `choose_processor_smt` (`sched_prim.c`). That function already consults two per-pset masks that are always zero on Intel, because only the ARM performance controller writes them:

- `perfcontrol_cpu_preferred_bitmask` (pset+`0x8a0`): among idle CPUs, try these first;
- `perfcontrol_cpu_migration_bitmask` (pset+`0x8a8`): CPUs to avoid, including the thread's last-CPU hint.

The hook fills both from the thread's effective QoS (`proc_get_effective_thread_policy(thread, TASK_POLICY_QOS)`), calls the original and clears them. It runs under the pset lock, and any value is valid for the kernel. To find the offsets on another version: disassemble `_choose_processor_smt` and look for the idle-CPU mask being `and`ed with `0x8a0(%r13)`, followed by `cpu_preferred_last_chosen` (+`0x10`).

Mode 4 needs two more hooks, because an idle P-core pulls from the shared `dualq` run queue without going through CPU selection:

- **`sched_dualq_choose_thread`**: a P-core refuses a background thread from the queue. The function is static; its address comes from the `_sched_dualq_dispatch` table (+`0x30`), validated by `choose_processor` at +`0x58`.
- **`sched_dualq_thread_avoid_processor`** (+`0xf0`): a background thread already running on a P-core is moved off. The kernel requeues it with `SCHED_REBALANCE`.

### 2b. HyperThreading
The kernel builds its topology from the CPUID "per package" fields (leaves 1 and 4). On hybrid chips they hold the maximum addressable ids (`machdep.cpu.logical_per_package` = `cores_per_package` = 128), so the kernel concludes 1 thread per core: every HT thread becomes its own core, primary of itself (`processor_primary`), and `choose_processor_smt` does not know which CPUs are siblings. **Why half the P-core graphs look idle.** Those flat graphs are the second thread of each P core. Activity Monitor shows one graph per logical CPU, ordered by `logical-cpu-id`, so the twelve P-core graphs alternate primary, secondary, primary…, and a secondary is only used once every primary is busy. Measured here with `tools/cpuuse` (5 s samples, foreground loops), kext in mode 2 against the plugin off:

| foreground threads | mode 2 P / E | plugin off P / E | load on the six P secondaries |
|---|---|---|---|
| 1 | 298 % / 68 % | 312 % / 114 % | 0 % each |
| 6 | 474 % / 360 % | 768 % / 345 % | 2–7 % |
| 8 | 687 % / 351 % | 867 % / 366 % | 11–33 % (35–62 % off) |
| 12 | 971 % / 390 % | 1103 % / 391 % | 34–87 % |
| 16 | 1137 % / 387 % | 1147 % / 394 % | 84–99 % |

A single thread runs on one CPU, and macOS picks the lowest-numbered idle CPU, which is a P primary, so the six secondaries read 0 % at one thread both with and without the plugin. They start working as soon as there are more runnable threads than primaries (8 threads: 11–33 %), and at twelve threads every P thread is at 34–87 %. The alternating idle graphs at light load are therefore HyperThreading, not a blocked core — and under load the plugin keeps secondaries *less* busy than the kernel does (11–33 % against 35–62 %), which is the ITMT-style placement it exists for; background work sits on the E cores meanwhile.

That topology is built before any kext loads and is left alone. IntelHybridCores groups the P-cores by the CPUID `0xB` core id (the lowest CPU number of each physical core is the primary) and, for foreground work, removes from the preferred mask and adds to the migration mask every secondary whose sibling is dispatching or running (`processor->state` ≥ 5).

### 3. `hw.perflevel` and totals
`kern_mib.c` already registers `hw.perflevel0` **and** `hw.perflevel1`; they only report "one type" because the Intel machine functions say so. IntelHybridCores replaces the `oid_handler` of those nodes (found from `_sysctl__children`) with one that answers per type. The same way it replaces `hw.physicalcpu(_max)` and `machdep.cpu.core_count` / `cores_per_package` / `logical_per_package`, keeping the original handler (used with `debug.hc_perf=0`).

### 4. Activity Monitor
Activity Monitor reads the IODeviceTree `cpus` service and, on each child, `cluster-type` (data `"P"`/`"E"`; byte `'E'` = Efficiency, `'P'` = Performance, `'M'` = a third type) and `logical-cpu-id`. Then it **sorts all children by `logical-cpu-id`**. On a PC the children are the ACPI processors (`C000@0`, `C00C@38`… the unit address is the x2APIC id), and ACPI usually declares more processors than exist; the unused ones get ids 64+ so they sort last.

### 5. HWP energy-performance preference (opt-in)
`IA32_HWP_REQUEST` (0x774) carries an energy-performance preference hint per logical CPU: 0 asks for performance, 0xFF for energy efficiency. The shapes of the two core types differ enough that one value cannot suit both, so `hchwp=P,E` (for example `hchwp=32,200`) lets each type sit at its own point on that curve, and `debug.hc_hwp` reports what every CPU accepted.

It is off unless asked for, and it writes only where HWP already runs. `CPUID.06H:EAX[7]` says whether the HWP MSRs exist, `[10]` whether the EPP field does, and `IA32_PM_ENABLE[0]` (0x770) whether they are legal: that bit is R/W1-Once, is 0 at power-on, and macOS never sets it, so a write to 0x774 before it is set raises #GP. The plugin therefore checks all three on each CPU and does nothing when HWP is disabled; `-hchwpenable` sets the bit itself, which hands the frequency decision to the hardware and cannot be undone before the next reset. Only bits 31:24 of `IA32_HWP_REQUEST` are written (min/max/desired and the activity window keep the platform's values), each write is read back and counted, and a CPU whose type the probe did not classify is skipped rather than guessed.

### 6. Power profiles (opt-in)
`hcprofile=N` applies one tuple per core type: HWP min/max/EPP, the package limits PL1/PL2 in `MSR_PKG_POWER_LIMIT`, and the Energy Efficient Turbo bit in `MSR_POWER_CTL`.

| profile | P min/max | P EPP | E min/max | E EPP | PL1/PL2 | EE turbo |
|---|---|---|---|---|---|---|
| normal | 0x08 / 0x2D (4.5 GHz) | 0x80 | 0x08 / 0x24 | 0x90 | 45/65 W | on |
| boost | 0x18 / 0x2F (4.7 GHz) | 0x00 | 0x10 / 0x24 | 0x20 | 70/95 W | off |
| safeguard | 0x08 / 0x2A (4.2 GHz) | 0x20 | 0x08 / 0x1C | 0x40 | 55/75 W | on |

`hcthermal=90,80` adds hysteresis on the existing 5 s power tick: boost drops to safeguard at 90 °C and returns only below 80 °C. The HWP part keeps the gates from section 5, so where firmware left HWP off only PL1/PL2 and EE-turbo are written and `debug.hc_profrep` says so; each HWP max is clamped to the CPU's `IA32_HWP_CAPABILITIES.Highest`, and the package limits are skipped when firmware locked the MSR (bit 63) instead of pretending to write it. `debug.hc_telemetry` reports package temperature (`IA32_THERM_STATUS`), the peak MHz per core type (from `APERF`/`MPERF`) and the active profile; `tools/hc-boostctl.sh` switches profiles without a reboot and `tools/cpu-boost.1s.sh` is a SwiftBar plugin that shows the same line in the menu bar. The `SMCNvidiaGPUStatus` menu bar app shows the same readout in its CPU section and switches the profile from its right-click menu (`CPU power profile`), so a profile change needs neither a terminal nor a reboot.

### 7. Battery ↔ AC
The battery service (`IOPMPowerSource`, e.g. `AppleSmartBattery`) is published once at boot: the publish notification does **not** fire again on plug/unplug. IntelHybridCores keeps the service and reads `ExternalConnected` every 5 s (`thread_call`).

### Pitfalls (each one cost a panic or a failed test)

- **About This Mac picks the CPU name from `machdep.cpu.core_count`.** It combines the SMBIOS processor type with that total and looks it up in a table of CPUs Apple shipped. With 16 "cores" nothing matches and it shows the real CPUID name; with type `0x0F01` (Xeon W, common in OpenCore configs) and 10 cores it matches the iMac Pro's "Xeon W 10-Core". That is why the default (`hc_perf=2`) fixes `hw.physicalcpu`, which programs use, and leaves the kernel's `machdep.cpu.core_count`. Setting `ProcessorType` to a Core i5 code on a MacBookPro16,1 SMBIOS (a model that only had i7/i9) gives an "unknown" CPU.

- **The Tahoe kernel is built with LTO.** `ml_get_cpu_types`, `ml_get_cpu_number_type` and friends were folded into `sysctl_hw_generic` as constants: hooking those functions changes nothing. Hence the sysctl handler swap.
- **Static sysctls live in `__DATA_CONST`**, read-only after boot: writing `oid_handler` directly **panics**. Write through Lilu's `MachInfo::setKernelWriting`.
- **Unused arguments are not passed.** `thread_select` calls `choose_thread` with only `(processor, priority)` because the original ignores the rest; the third argument (`prev`) is garbage.
- **Refusing a thread needs `must_idle`.** If `choose_thread` returns nothing while the queue is non-empty, `thread_select` loops forever. Set `processor->must_idle` (+`0x71`), the same exit the kernel uses for NO_SMT threads.
- **Functions starting with a relative jump** (`ml_cpu_get_info_type`, `ml_cpu_cache_sharing`, `ml_get_cpu_number_type`) do not work with Lilu's trampoline.
- **In zsh, `log` is a builtin.** To read the system log, use `/usr/bin/log show`.
- Logs from kexts injected by OpenCore often do not reach `log show`; IntelHybridCores keeps its last messages in `sysctl debug.hc_log`.

## License and credits

MIT, © 2026 Rodrigo Lacerda Rangel Santos. Uses [Lilu](https://github.com/acidanthera/Lilu) and [MacKernelSDK](https://github.com/acidanthera/MacKernelSDK) (acidanthera). Kernel names and structures come from the open-source [xnu](https://github.com/apple-oss-distributions/xnu). Not affiliated with Apple or Intel.
