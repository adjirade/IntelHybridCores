# Architecture

Derived by reading `src/IntelHybridCores.cpp` (577 lines at commit `e2e2f46`, version 0.2.0) and
`build.sh`. Every claim below is traceable to that file; line numbers refer to it. This document
describes the code as it is, not as the README describes it. Where the two differ, the code wins.

Scope: what the kext hooks, which kernel offsets and signatures it trusts, how it initialises, what
it exposes through sysctl, and which assumptions are hard limits for future work.

## 1. Build and packaging

- `build.sh` compiles one C++ translation unit plus `Info.plist` and Lilu's `plugin_start.cpp`, links
  against `MacKernelSDK/Library/x86_64/libkmod.a` and `-lcc_kext`, ad-hoc codesigns, and copies the
  bundle to `build/`. Requires `DEPS` pointing at a folder with `MacKernelSDK` and `Lilu.kext`
  (`Lilu.kext/Contents/Resources` holds the headers/library).
- Flags of note: `-mkernel -fno-exceptions -fno-rtti -fapple-kext -std=gnu++17`,
  `-mmacosx-version-min=13.0`, `-O2 -g`, and `-DPRODUCT_NAME/-DMODULE_VERSION` fed from
  `Info.plist` (`CFBundleShortVersionString` = 0.2.0).
- Bundle id `io.github.rodgod-rr.IntelHybridCores`, `OSBundleRequired = Root`,
  `OSBundleLibraries` requires `as.vit9696.Lilu >= 1.6.4`.
- The kext is a Lilu plugin only: no `IOKitPersonalities` matching hardware, nothing to attach to.
  A kext personality exists (`IOResources`) but all work happens in the patcher-load callback.

## 2. Entry point and initialisation order

```cpp
PluginConfiguration ADDPR(config) {
    PRODUCT_NAME, MODULE_VERSION, LiluAPI::AllowNormal,
    bootargOff[] = {"-hcoff"}, bootargDebug[] = {"-hcdbg"},
    nullptr, 0, KernelVersion::Tahoe, KernelVersion::Tahoe,
    lilu.onPatcherLoadForce([](void *, KernelPatcher &patcher) { hcInstall(patcher); })
};
```

`KernelVersion::Tahoe` for both minimum and maximum means the kext only loads on macOS 26.x; the
OpenCore entry should keep `MinKernel 22.0.0` for the kext's own `-mmacosx-version-min`, but the
plugin itself gates on Tahoe.

`hcInstall()` (line 521) runs once, in the patcher-load context, and in this order:

1. Register `debug.hc_mode`, `debug.hc_stat`, `debug.hc_log` (line 522). Registered before any
   hardware check, so they exist even when everything below bails out.
2. `CPUID.07H:EDX[15]` hybrid check; if clear → state 4, log, return.
3. Resolve kernel symbols: `_choose_processor_smt` (`fn`), `_proc_get_effective_thread_policy`
   (`gQos`), `_processor_array` (`gProcArray`), `_cpu_number` (`gCpuNumber`),
   `_mp_rendezvous_no_intrs` (`rdv`). Any missing → state 2, return.
4. `rdv(hcProbe, nullptr)`: on every CPU, with interrupts off, read CPUID `0x1A` (core type),
   `0xB` (x2APIC id and shift), `4` (L1i/L1d/L2/L3 sizes, L2 id). No allocation, no logging.
5. Build `gPMask` (core type `0x40`) and `gEMask` (`0x20`), verifying for each present processor
   that `processor_array[i].cpu_id == i` (offset `0x48`). Mismatch → state 3, return. Either mask
   empty → state 4, return.
6. `schedInstall(patcher, fn)` — scheduler hooks and mode parsing (section 5).
7. `perfInstall(patcher)` — `hw.perflevel*` handlers and core totals (section 6).
8. Parse `hcpower=B,A`; register `debug.hc_power` (always, line 553).
9. Only if `gState == 1`: match `IOPMPowerSource`, allocate `gPwrTc`, add a publish notification
   (section 8).

State codes (`gState`, line 79): `0` not set (bailed before a check, e.g. `-hcschedoff`),
`1` ok, `2` symbols missing, `3` kernel layout differs, `4` not hybrid / one type missing,
`5` route failed, `6` E-cores are not SMT primaries, `7` scheduler offsets unresolved (see section 12).

## 3. Global state

| Global | Line | Meaning / lifetime |
|---|---|---|
| `gChOrg, gCtOrg, gAvOrg` | 73 | Trampoline addresses of the three routed functions; 0 = not routed |
| `gQos` | 74 | `_proc_get_effective_thread_policy(thread, TASK_POLICY_QOS)` |
| `gProcArray` | 75 | `_processor_array`, indexed by CPU number, 64 entries max |
| `gMode` | 77 | `volatile int`, 0–4, read in every hook; written by sysctl/boot-arg/power polling |
| `gPMask, gEMask` | 78 | CPU bitmasks, written once at init, read-only afterwards |
| `gState` | 79 | Init result; `1` gates the power notifier |
| `gStrictOk` | 80 | Both strict-mode hooks routed and their offsets used by them validated |
| `gSt[9]` | 81 | Counters: bg E/P, fg P/E, utility E/P, strict refused/moved/swapped |
| `gSmtSt[3]` | 82 | fg on P: primary, secondary with idle sibling, secondary with busy sibling |
| `gPPrimMask, gPSecMask` | 83 | One thread per physical P-core chosen as primary (lowest CPU number of the core id) |
| `gSib[64]` | 84 | For a P-secondary, its primary CPU number |
| `gSmtAware` | 85 | False when every P-core has a single thread |
| `gSmtOn` | 86 | `volatile int`, runtime `-hcsmtoff` equivalent |
| `gBatMode, gAcMode` | 89 | Modes for battery/AC, defaults 4 and 2 |
| `gPowerAuto` | 90 | `hcpower` enabled |
| `gPwrNotifier` | 91 | Matching notification, never removed |
| `gCoreType, gApic, gCoreId, gL2Id, gCache` | 94–95 | Per-CPU CPUID probe results, read-only after init |
| `gPerfOn` | 223 | `volatile int` 0–3, see section 6 |
| `gTyLog, gTyPhys, gTyL2Share, gTyCache` | 224 | Per-type aggregates computed once |
| `gHwGeneric` | 225 | Original `sysctl_hw_generic` handler, used as fallback |
| `gTopoOid, gTopoOrg, gTopoKind` | 253–255 | Up to 6 replaced `hw.physicalcpu*` / `machdep.cpu.*` nodes |
| `gLog[1536]` | 52 | Ring-ish text buffer for `debug.hc_log`; reset to empty on overflow |
| `gPwrSrc, gPwrTc, gLastAC` | 304–306 | Retained battery service, `thread_call`, last AC state |

## 4. Kernel structure offsets

The four scheduler entries (`pref`, `mig`, `sched_pri`, `primary`) are mutable: they start at the
25G332/25G342 table below and `resolveChooseOffsets()` may replace them at load time (section 13).
The remaining entries are only used by the strict-mode block and stay table values guarded by the
`c1`/`c2`/`c3`/`c4`/`a1`/`p1` byte checks.

| Constant | Offset | Object | Consumed by |
|---|---|---|---|
| `kPrefOff` | `0x8a0` | pset: `perfcontrol_cpu_preferred_bitmask` | `chHook` (write), validated by `pPref` bytes |
| `kMigOff` | `0x8a8` | pset: `perfcontrol_cpu_migration_bitmask` | `chHook` (write), validated by `pMig` |
| `kSchedPriOff` | `0x434` | thread: `sched_pri` (int16) | `chHook`, `strictBg`, validated by `pPri` |
| `kThBoundProc` | `0x4b0` | thread: `bound_processor` | `avHook`, validated by `a1` |
| `kProcState` | `0x00` | processor: `state` (4 idle, 5 dispatching, 6 running) | `bestECpu`, `chHook`, `avHook` — **not** byte-validated |
| `kProcPset` | `0x28` | processor: `pset` | `ctHook`, appears in `c1` |
| `kProcCurPri` | `0x30` | processor: `current_pri` | `bestECpu`, validated by `p1` |
| `kCpuIdOff` | `0x48` | processor: `cpu_id` | `isPCpu`, init cross-check `cpu_id == index` |
| `kProcMustIdle` | `0x71` | processor: `must_idle` (bool) | `ctHook`, validated by `c4` |
| `kProcBoundRq` | `0x268` | processor: `bound_run_queue` | `ctHook`, appears in `c1` |
| `kProcPrimary` | `0x618` | processor: `processor_primary` | E-primary check in `schedInstall`, validated by `pPrim` |
| `kPsetMainRq` | `0x110` | pset: main `run_queue` | `ctHook`, appears in `c1` |
| `kRqHighq` / `kRqCount` / `kRqQueues` | `0x00` / `0x18` / `0x20` | `run_queue` | `ctHook`, validated by `c2`/`c3` |

Kext-owned constants that are *not* structure offsets but still kernel ABI:

| Constant | Value | Meaning | Risk on OS change |
|---|---|---|---|
| `kQosPolicy` | `0x35` | `TASK_POLICY_QOS` flavour for `proc_get_effective_thread_policy` | Low, policy ids are stable |
| `kRtPri` | `97` | `BASEPRI_RTQUEUES`: real-time threads are never touched | Low |
| `kStrictMaxPri` | `20` | Above this base priority a background thread escapes mode 4 | Low |
| `kHwNPerf` | `10 | 1<<30` | `hw.nperflevels` arg2 (`HW_NPERFLEVELS | CTLHW_NODE`) | Medium, from `kern_mib.c` |
| `kHwPerfFlag` | `1<<29` | `CTLHW_PERFLEVEL` flag on every `hw.perflevel*` child | Medium |
| perflevel `arg2 & 0xff` | `11`–`21` | child id: 11 physicalcpu, 12 physicalcpu_max, 13 logicalcpu, 14 logicalcpu_max, 15 l1i, 16 l1d, 17 l2, 18 cpusperl2, 19 l3, 20 cpusperl3, 21 name | **High**: a renumbering silently returns wrong values |
| dualq table indices | `0x30`, `0x58`, `0xf0` | `choose_thread`, `choose_processor`, `thread_avoid_processor` | Medium; `choose_processor == fn` is the gate |
| CPU count | `64` | Array bound for `processor_array`, `gSib`, CPUID arrays | Hard limit, no CPU with more threads supported |

## 5. Scheduler hooks

Install path: `schedInstall` (line 459).

1. `-hcschedoff` → log and return (leaves `gState` untouched, so the E-primary check and mode
   parsing never run, and `debug.hc_smt` is never registered).
2. Byte validation inside `_choose_processor_smt`, first `0x400` bytes unless noted:
   - `pPref` `49 8b 95 a0 08 00 00` (`movq 0x8a0(%r13),%rdx`)
   - `pMig` `49 8b 8d a8 08 00 00` (`movq 0x8a8(%r13),%rcx`)
   - `pPri` `66 41 83 bc 24 34 04 00 00 61` (`cmpw $0x61,0x434(%r12)`)
   - `pPrim` `4c 8b b6 18 06 00 00` (`movq 0x618(%rsi),%r14`), searched in the first `0x40` bytes
   - Any miss → state 3, no hooks at all.
3. E-core sanity: for every E CPU, `processor_primary == processor`. Failing → state 6 (this is the
   `CpuTopologyRebuild` default / `ctrsmt=full` case, where E-cores are SMT siblings of P-cores).
4. SMT map unless `-hcsmtoff`: group P CPUs by CPUID `0xB` core id; lowest CPU number of a core is
   the primary (`gPPrimMask`), the rest are secondaries (`gPSecMask`, `gSib[sec] = prim`).
5. `routeFunction(fn, chHook, true)`; failure → state 5.
6. Strict mode: `tbl = _sched_dualq_dispatch`; only if `tbl[0x58/8] == fn` (table layout confirmed):
   validate `c1` (`movq 0x28(%rdi)`, `lea 0x110(%r8)`, `movl 0x268(%rcx)`) in the first `0x20`
   bytes of `choose_thread`, plus `c2` `83 7f 18 00` (`cmpl $0,0x18(%rdi)`, `run_queue.count`),
   `c3` `48 8b 44 c7 20` (`movq 0x20(%rdi,%rax,8)`), `c4` `c6 41 71 01`
   (`movb $1,0x71(%rcx)`, `must_idle`) in the first `0x140`; validate `a1` in `avoid_processor`;
   validate `p1` `8b 46 30` (`movl 0x30(%rsi),%eax`) in `fn`. All routing steps must succeed for
   `gStrictOk`.
7. Parse `hcmode=N` (clamped 0–4; 4 falls back to 3 unless `gStrictOk`). Set `gState = 1`, register
   `debug.hc_smt` when `gSmtAware`.

Hook contracts (all run in the scheduler, under the pset lock; no allocation, no sleep, no new
locks, no logging):

- `chHook(pset, processor, thread, options)` = `choose_processor_smt`:
  real-time threads (`sched_pri >= 97`) and mode 0 bypass. `hcClass(qos, mode)`:
  qos 1/2 (maintenance, background) → wants E; qos 3 (utility) → E only when `mode >= 3`;
  qos 0/4/5/6 (unspecified, legacy, user-initiated, user-interactive) → P when `mode >= 2`.
  Writes `pref`/`mig` masks, calls the original, zeroes both masks, then in mode 4 may replace a
  P-core answer with `bestECpu()`. Counters updated afterwards.
- `ctHook(processor, priority, prev, reason)` = `sched_dualq_choose_thread`: only mode 4, only on a
  P-core with an empty bound run queue; if the pset run queue is non-empty and its highest priority
  (`hq`) is `>= priority`, and the head thread is a strictly-background thread (`strictBg`), sets
  `must_idle` and returns `nullptr`. `must_idle` is mandatory: without it `thread_select` spins
  forever on a non-empty queue.
- `avHook(processor, thread, reason)` = `sched_dualq_thread_avoid_processor`: original first, then
  mode 2+/P-core/not-bound-to-that-processor/strictly-background. Mode 4 always moves; modes 2–3
  move only when an E-core is idle.

`strictBg(thread)`: `sched_pri < 20` and effective QoS 1 or 2. A background thread promoted above
20 (holding a lock a foreground app waits on) therefore escapes mode 4.

Execution context: `chHook` and `ctHook` run inside the scheduler with the pset lock held and
preemption disabled, so they only read kernel structures and write the two pset masks (cleared
before returning). `avHook` runs from `thread_avoid_processor` in the same scheduling context. The
hooks allocate nothing, log nothing, take no new lock, and guard against null arguments by calling
the original implementation.

## 6. `hw.perflevel*`, core totals and labels

`perfInstall` (line 395):

1. `-hcperfoff` → return. `hcperf=N` sets `gPerfOn` (0 off, 1 all, 2 default, 3 below).
2. Per type: count logical CPUs, unique physical cores (CPUID `0xB` core id) and unique L2 ids;
   take L1i/L1d/L2/L3 from the first CPU of each type. Missing data → log and return.
3. Find `_sysctl__children` → `hw` → `nperflevels` (must have arg2 `kHwNPerf`) and `perflevel0/1`.
   For each child of `perflevel0/1`: its handler must be `gHwGeneric`, arg2 must carry
   `kHwPerfFlag`, arg1 must equal the level, else log `perflevel: child ... differs` and return.
   Max 39 children plus `nperflevels`.
4. Collect up to 6 topology nodes: `hw.physicalcpu`, `hw.physicalcpu_max`,
   `machdep.cpu.core_count`, `machdep.cpu.cores_per_package`, `machdep.cpu.logical_per_package`
   (missing ones only log).
5. Enable kernel writing through Lilu (`MachInfo::setKernelWriting`) — the nodes live in
   `__DATA_CONST`; a plain store panics — swap handlers, disable writing, then register
   `debug.hc_perf`. Denied write → log and return (no `hc_perf` sysctl).
6. Schedule `dtLabel` 10 s later (ACPI processor nubs do not exist at patcher load).

`perfHandler` answers: `nperflevels` = 2; per-type physical/logical counts, L1i, L1d, L2, cpusperl2,
L3, cpusperl3 (= sum of both types) and name (`Performance` / `Efficiency`). Anything else goes to
`gHwGeneric`.

`topoHandler` answers the nodes collected in step 4, but only when `gPerfOn` allows:
mode 0 → original; mode 2 (default) → `hw.physicalcpu(_max)` replaced, `machdep.cpu.*` original;
mode 3 → the opposite; mode 1 → both replaced. Rationale (line 223): "About This Mac" derives the
CPU marketing name from `machdep.cpu.core_count` + SMBIOS processor type.

`dtLabel` (line 359) walks `IODeviceTree:/cpus` children, parses the unit address as the x2APIC id,
maps it to a CPU number, sets `cluster-type` (`P`/`E` as a 2-byte `OSData`) and `logical-cpu-id`;
unmatched ACPI processors get ids from 64 upward so Activity Monitor sorts them last.

## 7. Sysctls and telemetry

| Name | Type | Flags | Handler | Notes |
|---|---|---|---|---|
| `debug.hc_mode` | int | RW, ANYBODY | `modeSysctl` | Refuses writes unless `gState == 1`; clamps 0–4; mode 4 → 3 without strict |
| `debug.hc_stat` | string | RD, ANYBODY | `statSysctl` | Single line, see layout below |
| `debug.hc_log` | string | RD, ANYBODY | `logSysctl` | Last ~1536 bytes of `hcLog` output |
| `debug.hc_perf` | int | RW, ANYBODY | `perfSysctl` | Registered only if the handler swap succeeded |
| `debug.hc_smt` | int | RW, ANYBODY | `smtSysctl` | Registered only if `gSmtAware` |
| `debug.hc_power` | string | RW, ANYBODY | `powerSysctl` | `"B,A"` to enable, `"0"` to disable |
| `debug.hc_kver` | string | RD, ANYBODY | `kverSysctl` | Kext version, Darwin major, `offsets signature|table`, the four scheduler offsets and the state; filled at the end of `hcInstall` |
| `debug.hc_boost` | int | RW, ANYBODY | `boostSysctl` | Mode-4 starvation guard threshold (0 = off, max 4096); same value as `-hcboost=N`, tunable without a reboot |
| `debug.hc_selftest` | string | RD, ANYBODY | `selftestSysctl` | Consistency check of the installed state: masks disjoint and non-empty, SMT sibling map symmetric, `mig == pref + 8`, every strict offset non-zero; `ok` or `FAIL` plus every offset in use |

`debug.hc_stat` layout, in order: `state <n>`, `strict-ok`, `smt|smt-off`, `mode <n>`, `auto`,
`P 0x..`, `E 0x..`, `off sig|tab` (which offsets are in use), `| bg E/P`, `| fg P/E`,
`| utility E/P`, `| strict refused/moved/swapped`, `| smt prim/sec-free/sec-cont`.

Counter mapping: `gSt[0..1]` = background answered with E / P; `gSt[2..3]` = foreground P / E;
`gSt[4..5]` = utility E / P; `gSt[6]` = strict refusals (thread left on the queue);
`gSt[7]` = threads moved off a P-core; `gSt[8]` = mode-4 swaps to `bestECpu`;
`gSmtSt[0..2]` = foreground on a P-primary / P-secondary with idle sibling / P-secondary with busy
sibling.

The counters (`gSt`, `gSmtSt`) are `uint64_t` incremented from several CPUs inside the scheduler with
`__sync_fetch_and_add`, and read without atomics by `statSysctl`. They are diagnostics: exact
accounting is not guaranteed, but increments are no longer lost to read-modify-write races.

## 8. Power-source auto mode

`IOService::serviceMatching("IOPMPowerSource")` + publish notification keep the service retained in
`gPwrSrc` (the publish notification does not fire again on plug/unplug). `pwrTick` reschedules itself
every 5 s via `thread_call_enter_delayed`; `pwrCheck` reads `ExternalConnected`, and only on a change
sets `gMode` from `gAcMode`/`gBatMode`. The `thread_call` is allocated only when `gState == 1`.
There is no notification or `thread_call` teardown path (the kext never unloads in practice).

## 9. Boot arguments

| Argument | Where parsed | Effect |
|---|---|---|
| `-hcoff` | Lilu plugin config | Plugin off entirely |
| `-hcdbg` | Lilu plugin config | Lilu debug logging |
| `-hcschedoff` | `schedInstall` | No scheduler hooks; also skips E-primary check, `hcmode` parsing and `debug.hc_smt` |
| `-hcperfoff` | `perfInstall` | No `hw.perflevel`, totals or labels; `perfInstall` returns before `debug.hc_perf` exists |
| `-hcsmtoff` | `schedInstall` | No SMT map, no SMT-aware foreground placement |
| `hcmode=N` | `schedInstall` | Boot mode 0–4 (clamped), default 2 |
| `hcperf=N` | `perfInstall` | 0 off, 1 all, 2 default, 3 totals only |
| `hcpower=B,A` | `hcInstall` | Mode B on battery, A on AC |
| `-hcresolve` | `schedInstall` | Force offset resolution even when the table matches (used to prove the resolver on a known kernel) |
| `-hcnoresolve` | `schedInstall` | Never resolve; require the table to match, otherwise state 7 |
| `-hcforce` | `schedInstall` | Experimental: keep the 25G332/25G342 table when the signatures differ instead of refusing to hook |
| `-hcboost=N` | `schedInstall` | Mode 4 starvation guard: after N strict actions inside a 100 ms window, stop being strict until the window ends (mode-3 behaviour), then resume. Default 0 = off; counter `boost` in `debug.hc_stat` |

## 10. Hard limits and assumptions

1. **E-cores must be SMT primaries.** With `CpuTopologyRebuild` in its default mode or
   `ctrsmt=full`, E-cores become SMT siblings of P-cores and the scheduler part disables itself
   (state 6). Two working configurations exist in the field: CTR disabled/absent, or CTR with
   `ctrsmt=off`. `ctrsmt=full` and CTR's default mode never work.
2. **64 CPUs.** Every per-CPU array is 64 entries; `cpu_number()` outside 0–63 is dropped silently.
3. **One pset.** The preferred/migration offsets are applied to the pset passed to
   `choose_processor_smt`; there is no per-pset initialisation. A single-pset Intel machine is
   assumed.
4. **One owner of the sysctl handlers.** The plugin assumes every `hw.perflevel*` child still uses
   `sysctl_hw_generic` and that `hw.nperflevels` still carries `kHwNPerf`. Anything else (another
   kext, or an OS change) makes it bail out with a log line instead of patching blindly.
5. **The topology the kernel built stays as is.** The kext corrects the *reported* totals
   (`hw.physicalcpu*`, `machdep.cpu.*`) and the scheduler decisions, never `processor_primary` or the
   pset membership.
6. **No unload path.** `kern_stop` is the generated stub; notifications, `thread_call`s and swapped
   sysctl handlers are never reverted.

## 11. Source map

| Lines | Content |
|---|---|
| 1–47 | Header comment: purpose, modes, boot args, offsets provenance |
| 52–61 | `hcLog` + `gLog` buffer |
| 64–71 | Kernel offsets and ABI constants |
| 73–117 | Globals, CPUID helpers, `hcProbe` |
| 119–149 | `fld`, `isPCpu`, `hcClass`, `strictBg`, `bestECpu` |
| 151–220 | `chHook`, `ctHook`, `avHook` |
| 223–267 | `perfHandler`, `topoHandler` and their aggregates |
| 268–303 | `modeSysctl`, `statSysctl`, `perfSysctl`, `logSysctl`, `smtSysctl` |
| 304–350 | power polling: `gPwrSrc`, `pwrCheck`, `pwrTick`, `powerSysctl`, `pwrSourcePublished` |
| 352–393 | `hasBytes`, `dtLabel`, `oidFind` |
| 395–457 | `perfInstall` |
| 459–519 | `schedInstall` |
| 521–577 | `hcInstall`, plugin configuration |

## 12. Implemented in this fork: scheduler offset resolution (plan 1.1)

`resolveChooseOffsets(fn)` (in `schedInstall`) derives four offsets from instruction bytes and only
accepts a window where every candidate passes a structural check:

| Offset | Signature (wildcards = decoded displacement) | Checks |
|---|---|---|
| `pset.preferred` | `49 8b 95 <disp32>` | 8-aligned, `0x400..0x1000` |
| `pset.migration` | `49 8b 8d <disp32>` | equals preferred + 8, same 0x400 window |
| `thread.sched_pri` | `66 41 83 bc 24 <disp32> 61` | even, `0x200..0x800`, same window |
| `processor.primary` | `4c 8b b6 <disp32>` | 8-aligned, `0x400..0x800`, same window, different from sched_pri |

Selection policy, in order:

1. If the 25G332/25G342 table patterns all match and `-hcresolve` is absent, use the table and log
   `offsets: table ...`. This is byte-identical to 0.2.0 behaviour on the kernels it shipped for.
2. Otherwise resolve. Success logs `offsets: resolved pref ... prim ...` (plus `(same as table)` when
   the result equals it) and `debug.hc_stat` reports `off sig`.
3. Table mismatch, resolution failure, or `-hcnoresolve` with a mismatching table → state 7, the
   scheduler hook is **not** installed, and the reason is in `debug.hc_log`. Nothing is guessed: the
   kext can only lose the feature, never apply an unvalidated offset.

Verification done on macOS 26.7.3 (25G342): the algorithm was replayed offline against
`/System/Library/Kernels/kernel` (`tools/scan-kernel.py` plus a direct port of the C++ loop) and
returns `0x8a0, 0x8a8, 0x434, 0x618` for every plausible function start, i.e. the same values the
table uses. Runtime confirmation is `-hcresolve` in the boot-args: the log line must end in
`(same as table)`.

Strict mode (plan 1.1 stage 2) is resolved the same way: the dualq table still has to point at
`choose_processor_smt`, but its `choose_thread` / `thread_avoid_processor` bodies are now scanned.
`resolveDualqOffsets()` takes `processor.pset`, `pset.main_rq` and `processor.bound_rq` from the c1
signature, then `run_queue.count`, `run_queue.queues` and `processor.must_idle` from the first in-range
candidate at or after c1 (the table keeps them at +83, +96 and +292 bytes), and
`thread.bound_processor` from the first `mov disp32(%rsi),%r14` in the first 0x20 bytes. Every value is
range- and alignment-checked; `tools/verify-strict-resolve.py` replays the algorithm offline over 768
possible function starts and requires a single outcome equal to the table. `processor.current_pri`
stays table-only (`-hcforce` may keep the full table), because `mov disp8(%rsi),%eax` alone cannot be
pinned to the right instruction.

Persistence (plan phase 2, userspace only): `tools/install-persist.sh` installs a LaunchDaemon that
runs `tools/hc-persist.sh` at boot and applies `hc_mode`, `hc_power`, `hc_smt` and optionally
`hc_boost` from `/Library/Application Support/IntelHybridCores/settings.plist`. Nothing in the boot
path depends on it: if the kext is missing or a value is rejected the script logs and exits. Because
`hc_boost` is applied after boot, it overrides the `hcboost=` boot argument from that moment on, so a
tuned guard threshold survives a reboot without touching the OpenCore config.

Per-application rules (plan phase 4) are userspace as well: `tools/hc-app-rules.sh` polls the
frontmost application with `lsappinfo` every `HC_RULES_INTERVAL` seconds (default 2) and applies the
`hc_mode` found in `/Library/Application Support/IntelHybridCores/app-rules.plist` — a `default` key
plus one integer per bundle id — logging only transitions to
`/var/log/intelhybridcores-apps.log`. The kernel needs no IOUserClient for this, and a wrong rule can
only change a mode. `tools/install-persist.sh <mode> <power> <smt>` installs all three daemons
(`persist`, `bootlog`, `apprules`); the two one-shot ones exit 0 after running.

Starvation guard (plan 1.5): mode 4 refuses a P core to a background thread even when that thread holds
a lock a foreground thread is spinning on. With `-hcboost=N`, every strict action (refusal in
`choose_thread`, avoid in `thread_avoid_processor`, move in `choose_processor_smt`) is counted inside a
100 ms window; once the count exceeds N, the three strict paths stand down until the window expires and
the mode behaves like 3, then strictness resumes. The guard can only relax, never move a thread the
kernel would not have chosen, and it is off by default, so mode 4 without the argument is unchanged.
Only the two blocking paths count towards the threshold — a refusal in `choose_thread` and an avoid in
`thread_avoid_processor`. `choose_processor_smt` runs for every decision and is checked but not
counted: counting it saturated the window instantly and left mode 4 permanently relaxed under load.
`boost` in `debug.hc_stat` counts the decisions taken while relaxed; `debug.hc_boost` changes the
threshold at runtime (0–4096; larger values are rejected, while the boot argument clamps). Under the
14-process load in `docs/testing/guard-tuning-20261126.md` a 3-minute mode 4 soak relaxed 93.6 % of
strict decisions at 512, 3.2 % at 2048 and 0 % with the guard off, all holding `state 1`: at 512 the
guard is an off switch rather than a valve. The boot argument on this install is therefore
`hcboost=2048`, the measured value that leaves normal loads fully strict and still gives mode 4 a way
out of a genuine contention storm. The mode-2 soak in the same file leaves `refused` and `boost` at
zero, which is the intended scoping: the guard only counts the strict mode-4 paths.

HWP energy-performance preference (plan phase 3): `hchwp=P,E` sets `IA32_HWP_REQUEST[31:24]` per core
type, and the CPU -> type map it uses is the same CPUID.1Ah one the scheduler got, so a CPU the probe
did not classify is skipped instead of guessed. Three gates are checked on every CPU before the MSR is
even read: `CPUID.06H:EAX[7]` (the HWP MSRs exist), `[10]` (the EPP field exists) and
`IA32_PM_ENABLE[0]` (HWP is enabled). The last one decides everything: `IA32_PM_ENABLE` (0x770) is
R/W1-Once, is 0 at power-on, and macOS never sets it, while every other HWP MSR raises #GP until it is
set — a wrong access is a fault, not a degraded hint. So the plugin refuses to touch 0x774 unless that
bit is already 1, and `-hchwpenable`, which sets it irreversibly until the next reset, is a separate and
explicit argument. Only bits 31:24 are modified, leaving min/max/desired and the activity window at the
platform's values; each write is read back and compared, and `debug.hc_hwp` reports the per-CPU
counters (applied, failed, not-enabled, no-hwp, no-epp, bad-type). Off by default: without `hchwp=` no
MSR is read or written at all. Not yet observed on hardware — the first boot with the argument and its
`debug.hc_hwp` line are the test, and dropping the argument restores the previous behaviour.

Power profiles (plan phase 6): `hcprofile=N` (0 normal, 1 boost, 2 safeguard) and `debug.hc_profile`
at runtime apply one tuple per core type — `IA32_HWP_REQUEST` min/max/EPP, `MSR_PKG_POWER_LIMIT`
PL1/PL2 and the Energy Efficient Turbo bit in `MSR_POWER_CTL` — while `hcthermal=hot,cool` adds the
hysteresis step on the existing 5 s battery tick (boost drops to safeguard at `hot`, returns only below
`cool`). Three deliberate deviations from the plan it implements: (a) the HWP part keeps the gates above,
so where firmware left HWP disabled only PL1/PL2 and EE-turbo are written and `debug.hc_profrep` says
so; (b) every HWP max is clamped to that CPU's `IA32_HWP_CAPABILITIES.Highest` before the write, since
a level above the part's range is undefined rather than harmless; (c) the package limits are skipped
when `MSR_PKG_POWER_LIMIT[63]` is set, which is how firmware locks them, because writing a locked limit
is silently ignored. Telemetry (`debug.hc_telemetry`) reads `IA32_THERM_STATUS` / `IA32_TEMP_TARGET`
and derives per-core MHz from `APERF`/`MPERF` against the base clock (2400 MHz P, 1800 MHz E here):
read-only, on demand, no timer of its own. Switching at runtime is a sysctl rather than an
`IORegistryEntry::setProperties` channel — this is a Lilu patcher, not an IOService, and the sysctl is
the path every other setting already uses (`tools/hc-boostctl.sh` and the SwiftBar example sit on top).
Not yet observed on hardware: none of this has run on a boot with the arguments, so
`debug.hc_profrep` and `debug.hc_telemetry` are what to read first, and dropping `hcprofile=` restores
plain scheduling.

Not implemented on purpose: Intel Thread Director. `CPUID.06H:EAX[23]` and the `IA32_HW_FEEDBACK_*`
MSRs exist on this chip, but consuming them needs a feedback interrupt and a thread-to-class map that
only Windows' scheduler reads; macOS has no consumer, and the two QoS classes the kernel understands
are already what the masks carry. A "favourite core" order within a type is not expressible either:
`choose_processor_smt` consumes two bitmasks, so every P core in the preferred mask is equal, and the
SMT-aware mask is the only ordering the hook can express. The four E cores share one L2 cluster here
(`hw.perflevel1.logicalcpu` = 4), so there is no inter-cluster placement decision to make.

Sleep/wake (plan 1.5b) has no kernel hook by design: the battery poll is a self-rescheduling
`thread_call` and the masks are static, so what can regress is the observable state. `tools/wake-check.sh
before` writes a snapshot and `... after` compares it once the machine has been woken, failing on a
reboot, a state other than 1, a non-monotonic `moved`, or a failing self-test. Verified on
2026-11-27 (25G342, `state 1`, mode 2): across a sleep/wake cycle the boot id was unchanged,
`debug.hc_selftest` still reported `ok state 1 off sig`, and `moved` went 1728012 -> 1774682, so the
hook state and the masks survive sleep.

Boot-loop detection (plan 1.3) is userspace on purpose: the kext never writes NVRAM, because a
mistake there costs a boot rather than a log line. `tools/boot-log.sh` appends one CSV line per boot
(timestamp, `kern.boottime`, uptime, `debug.hc_kver`) to `/var/log/intelhybridcores-boots.log` and
warns once when the previous boot lasted less than `HC_MIN_UPTIME` (default 180 s). A boot's
lifetime is the gap between consecutive boot epochs, not the uptime column: that column only says how
long the machine had been up when the daemon wrote the line, which is around 20 s on every boot, so
treating it as the lifetime flagged every healthy boot as a loop. It refuses to record an implausible
uptime, which also catches a mis-parsed `kern.boottime`.

Same increment, smaller items (plan 1.2/1.4/1.7/1.8): `debug.hc_kver`; `-hcforce`; atomic counter
increments; null guards at the top of the three hooks; `tools/soak.sh` (mixed load, periodic
`debug.hc_stat`, stops if the boot identity changes — `kern.bootsessionuuid`, not `kern.boottime`,
whose `usec` field moves when the clock is stepped), `tools/modeswitch.sh` (mode 0–4 and `hc_power`
cycling under load), a GitHub Actions build workflow and an issue template asking for
`tools/collect-diag.sh` output.

Benchmarks (plan phase 5) are generated, not transcribed: `tools/bench.sh` sweeps modes 0-4 over the
`tools/baseline.sh` scenarios plus a synthetic compile (best of three, quiet and under eight background
loops) and writes `docs/benchmarks.md`, while `tools/verify-topology.sh` asserts the reported topology
(13 checks: 10 physical / 16 logical CPUs, two perflevels, 6 and 4 cores, 12 and 4 threads, both
masks, `state 1`, strict mode available) so a regression in the totals or labels fails instead of
passing quietly. Geekbench, a small VM and package power stay manual; the generated file lists them as
not run rather than guessing.

Still table-only (they disable, rather than corrupt, on an unknown kernel): the strict-mode offsets
`pset 0x28`, `main_rq 0x110`, `bound_rq 0x268`, `rq.count 0x18`, `rq.queues 0x20`, `must_idle 0x71`,
`thread.bound_processor 0x4b0`, `processor.current_pri 0x30`, plus the two offset-0 fields
(`processor.state`, `run_queue.highq`). An OS change that breaks the `c1`/`c2`/`c3`/`c4` block simply
leaves strict mode unavailable (mode 4 falls back to 3), which the existing log already reports.

## 13. Corrections and additions to the improvement plan

- The plan lists offsets `0x8a0, 0x8a8, 0x30, 0x58, 0xf0, 0x71` as hardcoded values to replace with
  signature resolution. The real hardcoded set is larger: 13 structure offsets (section 4), the three
  dualq table indices, and eleven `hw.perflevel` child ids plus `kHwNPerf`/`kHwPerfFlag`. The
  `sysctl` constants are the least protected surface in the code — they are checked only for
  "handler is generic" and "flag is set", never for the child *numbering*.
- Offsets already guarded by instruction bytes: `0x8a0`, `0x8a8`, `0x434`, `0x618`, `0x4b0`,
  `0x71`, `0x268`, `0x110`, `0x30` (as `p1`), and the three table indices. Offsets **not** guarded:
  `kProcState 0x00`, `kProcPset 0x28`, `kCpuIdOff 0x48` (only cross-checked against
  `processor_array[i].cpu_id == i`), `kRqHighq/kRqCount/kRqQueues` beyond the `c2`/`c3` hints.
- The plan's target configuration says "CpuTopologyRebuild dinonaktifkan". The validated
  configuration on this laptop (i7-13620H) is CTR **enabled with `ctrsmt=off`**, which yields
  `state 1 strict-ok smt mode 2 P 0xfff E 0xf000`, 10 cores / 16 threads. Both configurations are
  valid; the code only cares that E-cores are primaries.
- Plan phase 3 (per-core HWP energy-performance hints) is implemented as an opt-in write of
  `IA32_HWP_REQUEST[31:24]` (`hchwp=P,E`), gated on HWP actually being enabled on the CPU; the gates
  and the reasons for them are in "HWP energy-performance preference" above. It is off unless the
  boot argument is given, so the placement win from the scheduler hooks still stands on its own.
- For the boot-loop counter (plan 1.3): the kext runs at patcher load, before `IODTNVRAM` is
  guaranteed to be published, and writes there are not available through a public early API. The
  realistic designs are (a) a root daemon that writes an NVRAM variable after a successful boot and
  a kext-side deferred read via the `IODTNVRAM` service once it publishes, or (b) the daemon edits
  the OC config / a marker file read by the *next* daemon run, with the kext only consulting NVRAM.
  Both need validation on hardware before being relied on.
