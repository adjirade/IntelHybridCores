---
name: Bug report
about: Something does not work with IntelHybridCores on your machine
labels: bug
---

## What happens


## Expected


## Diagnostics (required)

Run this on the machine and paste the whole file:

```sh
tools/collect-diag.sh
```

It contains `debug.hc_stat`, `debug.hc_log`, `hw.perflevel*`, the loaded kext versions and the
boot-args. Nothing personal is collected beyond `hw.model`.

## Machine

- CPU (P+E cores):
- macOS build (`sw_vers -buildVersion`):
- CpuTopologyRebuild: not installed / installed with `ctrsmt=off`
- Boot-args related to this kext (`hcmode`, `hcperf`, `hcpower`, `-hcschedoff`, ...):

## Kernel log around the failure

```sh
# panics
ls -lt /Library/Logs/DiagnosticReports/*.panic | head
```
