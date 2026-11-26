# Starvation guard (1.5) measurement — kext 0.5.1

Hardware: i7-13620H, 6P+4E, Darwin 25.6.0. Boot: `ctrsmt=off`, `-hcresolve`, `hcboost=512`.
Kext verified before the run: `debug.hc_kver` = `kext 0.5.1 ... offsets signature pref 0x8a0
mig 0x8a8 pri 0x434 prim 0x618 state 1`, `debug.hc_selftest` = `ok state 1 off sig`.

Load: 8 `taskpolicy -c background yes`, 4 foreground `yes`, 2 `dd` writers (14 processes).
Mode forced to 4 for the run, then restored to 2.

## Results

| hcboost | window | refused Δ | swapped Δ | boost Δ | relaxed share | state |
|---|---|---|---|---|---|---|
| 2048 | 30 s | 392841 | 22489 | 81329 | 19.6 % | 1 |
| 4096 | 20 s | 332514 | 23077 | 54469 | 15.3 % | 1 |

`boost` = decisions where the guard let the strict path fall back to the mode-3 answer
(`gSt[9]`); `refused` = `gSt[6]`+`gSt[7]`+`gSt[8]`, `swapped` = `gSt[5]` (`strict moved`).
Relaxed share = `boost / (refused + swapped)`.

Counters are cumulative and were not reset between the runs, so the table uses deltas from
the sample taken immediately before each run.

## Notes

- 0.5.0 counted `choose_processor` decisions too, so the window saturated immediately and
  mode 4 stayed permanently relaxed (`boost 2474292` against `refused 138789`). 0.5.1 counts
  only refusals and avoids; the share above is the fixed behaviour.
- Both runs held `state 1` and kept the core-type split under load
  (bg E/P ~200000/468000, fg P/E ~6700000/1100000), so the guard loosens the strict path
  instead of disabling the hook.
- Higher thresholds relax less (15.3 % at 4096 vs 19.6 % at 2048) at the cost of a later
  trigger. The window is 100 ms, so the thresholds correspond to roughly 20 500 and 41 000
  counted actions per second; the measured counts (~13 000 and ~16 600 per second) are
  averages, and the bursts inside a window are what actually trip the guard.
- `debug.hc_boost` is runtime-only. After a reboot the boot argument `hcboost=512` applies
  again unless the boot-args are changed.
- 30 s and 20 s under a synthetic load are not a soak; the earlier mode-2 soak runs
  (`soak-*.log`) still stand for long-run stability.
