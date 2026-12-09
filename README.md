# IntelHybridCores

<p align="center">
  <img src="assets/ihc-icon-256.png?v=1" width="128" alt="IntelHybridCores logo">
</p>

**Real P-cores and E-cores on Intel macOS (Alder Lake / Raptor Lake)**

Intel macOS never ran on a hybrid Mac, so it treats every core of an Alder Lake or Raptor Lake chip as equal. Background work competes with the foreground app for the P-cores. No tool shows which cores are the efficiency ones. Yet the Intel kernel already carries, unused, most of what Apple Silicon relies on to tell cores apart. IntelHybridCores is a Lilu plugin that fills those pieces in.

Portuguese version: [README.pt-BR.md](README.pt-BR.md)

## What it does

- Moves background work (Spotlight, Time Machine, photo analysis) to E-cores and keeps foreground on P-cores.
- Reports `hw.nperflevels` and `hw.perflevel0/1` with real core counts and cache sizes.
- Labels cores in Activity Monitor CPU History.
- Avoids the sibling thread of a busy P-core for foreground work (like Linux ITMT).
- Reports real physical core count in `hw.physicalcpu` and System Information.
- Switches mode by itself between battery and AC.

## Tested hardware

- MSI Katana 15 B13VFK
  - CPU: 13th Gen Intel Core i7-13620H (10 physical cores: 6 P-cores + 4 E-cores, 16 threads)
  - RAM: 16 GB
  - macOS: 26.7.3 (25G342)
  - Benchmark (openssl speed -multi 16 sha256): 2365138.37k (single block)

Also reported working on i9-13900H (6P + 8E) in issue #1.

## Warning

Kernel offsets come from xnu-12377 and were checked on macOS 26.7.2 (25G332) and 26.7.3 (25G342), on an i5-13450HX (6P + 4E). Each hook is installed only if the kernel instructions match byte for byte. On another macOS version, whatever does not match stays off. Use at your own risk, with a rescue USB at hand.

## Install

See `install/` and `tools/` in the repository. Key scripts:

- `tools/install-esp.sh`: install kext to ESP.
- `tools/install-persist.sh`: install persist daemon.

## Build

```bash
# see build.sh
./build.sh
```

## License

See [LICENSE](LICENSE).
"""
instructions">
Rewrite IntelHybridCores English README without copying from upstream.