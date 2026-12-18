# Changelog

## [0.8.0] - 2026-12-10

Merges the useful parts of upstream 0.3.0–0.4.2 and fixes the two defects found by the stability review.

### Fixed
- **Panic risk on the power-profile path.** Writing `IA32_HWP_REQUEST` (0x774), `MSR_PKG_POWER_LIMIT`
  (0x610) or `MSR_POWER_CTL` (0x1fc) on a CPU where that MSR does not exist raises a general-protection
  fault, and in a kext that is a kernel panic. Every access now sits behind a CPUID gate
  (`CPUID.06H:EAX[7]` for the HWP and package power MSRs, `EAX[1]` for the turbo MSR) and a sane power-unit
  check; the profile path skips and reports instead of writing. `debug.hc_profrep` says which gate stopped it.
  A prior 0.7.0 boot panic (`type 13`, `RCX = 0x774`) matches this failure mode.
- **Scheduler hot path took a shared locked cache line.** The diagnostics counters used one global array with
  `__sync_fetch_and_add` on every scheduling decision (about 17 000 decisions/s here, 2–3 locked operations
  each). Each CPU now writes its own row and `debug.hc_stat` sums the rows on read: no locked instruction and
  no cache-line sharing in the scheduler. Counters stay diagnostics, so exactness is unchanged in practice.

### Added (ported from upstream)
- `-hctput` / `debug.hc_tput=1`: throughput placement. Foreground takes idle P-primaries, then every E-core,
  then P HyperThreading siblings, so heavily threaded work uses all ten physical cores before HT. Off by default.
- `debug.hc_stat=N` (write): zeroes the counters; `N > 0` also samples how many P and E cores are busy every
  10 ms for N seconds and reports `occ` at the end of the line. No timer unless asked.
- `hcpl1=B,A` / `debug.hc_pl1` / `debug.hc_pl1_info`: package PL1 in MCHBAR (`+0x59A0`), per power source.
  Many laptop BIOSes pin this MMIO copy to the TDP, which is why writing only the MSR PL1 can change nothing.
  Writes only the PL1 field and its enable bit, never PL2, the MSR, the time windows or a locked register.
  Off by default. When it is on, the profile path leaves the package limits to it.
- `tools/check-layout.py`: checks every instruction signature and struct offset against a kernel binary
  without installing anything (upstream 0.4.2).

### Changed
- `debug.hc_profile=-1` stops the profile management (before this, a profile could not be turned off).
- Activity Monitor P/E labels are installed even when `hw.perflevel1` is missing (upstream 0.4.2), and no
  longer depend on the perflevel patch succeeding.
- Requires `com.apple.iokit.IOPCIFamily` (for the MCHBAR mapping). Without it the kext would not link (0.4.1).

### Verified on the test machine (2026-12-09, macOS 26.7.3 / 25G342, i7-13620H)
- Booted 0.8.0 from the EFI: `debug.hc_kver` = 0.8.0, `hc_selftest` = ok, topology 10 cores / 16 threads.
- `tools/test-power-profile.sh`: profiles 1, 2 and 0 each switched and returned (`hwp applied 16 skipped 0`,
  PL 70/95, 55/75, 45/65 W), counters kept moving, no panic, no hang.
- `debug.hc_pl1=45,45` wrote the MCHBAR copy (200 W -> 45 W, `writes 1`), `debug.hc_pl1=off` put the BIOS
  value back (200 W); no fault. `hcpl1` stays off by default.
- `debug.hc_stat=5` sampled occupancy and reported `occ`; the write-back to 0 zeroed the counters.
- `tools/bench-tput.sh`: 8 parallel fixed-work jobs, 3 rounds. tput 0 median 4.14 s, tput 1 median 4.17 s,
  inside the run-to-run spread, so throughput placement shows no measurable gain here. Keep it off.
- `tools/soak.sh 3 30`: 8 background + 8 foreground loops + read IO for 3 minutes, 6 samples; the counters
  moved every sample, `strict refused 0`, no fault word in the log (`docs/testing/soak-20261210-055645.log`).
- No new `Kernel-*.panic` since the boot (the last file is from 0.7.0 at 2026-12-09 12:06).

### Pending
- Long soak test (hours of mixed load), after the short tests above: `tools/soak.sh 240 300`, then read the
  last `hc_stat` line and check for a new `Kernel-*.panic`. Not run yet; the user will start it later.

## [0.7.0] and earlier

See the git history: power profiles, thermal hysteresis, HWP energy-performance preference, EPB/EPP
management, telemetry, the strict-mode starvation guard and the signature-based offset resolution.
