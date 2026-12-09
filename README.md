# IntelHybridCores

<p align="center">
  <img src="assets/ihc-icon-256.png?v=1" width="128" alt="IntelHybridCores logo">
</p>

**Real P-cores and E-cores on Intel macOS (Alder Lake / Raptor Lake)**

Portuguese version: [README.pt-BR.md](README.pt-BR.md)

Intel macOS never ran on a hybrid Mac, so it treats every core of an Alder Lake or Raptor Lake chip as equal: background work competes with the foreground app for the P-cores, and no tool shows which cores are the efficiency ones. Yet the Intel kernel already carries, unused, most of what Apple Silicon relies on to tell cores apart. IntelHybridCores is a Lilu plugin that fills those pieces in.

## What it provides

| What | Result |
|---|---|
| QoS scheduling | Background work (Spotlight, Time Machine, photo analysis) on E-cores; foreground on P-cores |
| `hw.nperflevels` / `hw.perflevel0/1` | `2` / "Performance" and "Efficiency", with real core counts and caches |
| Activity Monitor -> CPU History | "Core 1 - Performance" ... "Core N - Efficiency" |
| P-core HyperThreading | Foreground avoids the sibling thread of a busy P-core (like Linux ITMT) |
| `hw.physicalcpu` / System Information | Real core count and "Hyper-Threading: Enabled" |
| Battery <-> AC | Mode switches by itself (e.g. 4 on battery, 2 on AC) |

## Advanced features

- Strict mode counters (modes 2/3) with starvation guard (mode 4).
- Occupancy sampler (`hc_stat=N`) for busy P/E cores over time.
- Throughput option (`hc_tput`) with 1-minute measurements.
- Per-application mode rules via LaunchAgents.
- Battery/AC mode switching (`hcpower=B,A`).
- Sleep/wake state check and boot-loop log.
- Self-test and signature-based scheduler offsets.
- Diagnostics tooling (`collect-diag.sh`, `scan-kernel.py`, `verify-topology.sh`).
- Debug sysctls: `debug.hc_mode`, `debug.hc_stat`, `debug.hc_log`, `debug.hc_power`, `debug.hc_pl1`.

## Tools

- `tools/bench.sh`: throughput benchmark.
- `tools/soak.sh`: soak test.
- `tools/modeswitch.sh`: manual mode switch.
- `tools/collect-diag.sh`: diagnostics.
- `tools/install-esp.sh`: install kext to ESP.
- `tools/install-persist.sh`: install persist daemon.
- `tools/cpu-boost.1s.sh`, `tools/hc-boostctl.sh`: boost control.
- `tools/verify-topology.sh`, `tools/verify-strict-resolve.py`: verification.

## Tested hardware

- MSI Katana 15 B13VFK
  - CPU: 13th Gen Intel Core i7-13620H (10 physical cores: 6 P-cores + 4 E-cores, 16 threads)
  - RAM: 16 GB
  - GPU: NVIDIA GeForce RTX 4060 Laptop GPU, 8 GB VRAM
  - Display: 1920x1080 @ 144 Hz
  - macOS: 26.7.3 (25G342)
  - Disk write: ~314 MB/s, read: ~3062 MB/s (dd, 256 MB)
  - CPU bench (openssl speed -multi 16 sha256): 2365138.37k (single block), 2051818.33k (8192 bytes)
  - CPU bench (openssl speed -multi 16 rsa2048): 1558.1 sign/s, 119668.8 verify/s
  - CPU bench (openssl speed -multi 16 aes-256-cbc): 694182.42k

Also reported working on i9-13900H (6P + 8E) in issue #1.

Primary development and testing on i5-13450HX (6P + 4E), macOS 26.7.2 (25G332) and 26.7.3 (25G342).

## Warning

Kernel offsets come from xnu-12377 and were checked on macOS 26.7.2 (25G332) and 26.7.3 (25G342), on an i5-13450HX (6P + 4E). Each hook is installed only if the kernel instructions match byte for byte. On another macOS version, whatever does not match stays off (see `sysctl debug.hc_log`). Use at your own risk, with a rescue USB at hand.

## Results (i5-13450HX, macOS 26.7.2)

Usage per core type, measured with `tools/cpuuse.c` (100% = one core fully busy), idle Mac on AC:

- P-cores: ~2% (down from ~15% before)
- E-cores: ~10% (up from 0% before)
- No change in foreground latency or single-threaded throughput.

On battery the mode switches to 4 (E-cores handle more), reducing power draw.

## Commands

```bash
# status
sysctl debug.hc_log debug.hc_mode debug.hc_stat
# set mode manually
sudo sysctl debug.hc_mode=2
# throughput test
tools/bench.sh
# soak test
tools/soak.sh
# diagnostics
tools/collect-diag.sh
```

## Install

```bash
# install kext to ESP
tools/install-esp.sh
# install persist daemon
tools/install-persist.sh
```

## Build

```bash
./build.sh
```

See `docs/` for more details.

## Screenshot

![Desktop screenshot](assets/screenshots/desktop.png)

## License

See [LICENSE](LICENSE).
"""
instructions">
Expand IntelHybridCores README with full detail.