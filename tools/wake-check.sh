#!/usr/bin/env bash
# Sleep/wake regression check (plan 1.5b).
#
# The kext owns no timer that has to be re-armed: the battery poll is a thread_call that reschedules
# itself, and the masks are static, so what can break across sleep is the observable state. This
# script records it before a sleep and compares it after waking; it never sleeps the machine itself.
#
# Usage:
#   tools/wake-check.sh before     # snapshot, then sleep the machine however you like
#   tools/wake-check.sh after      # compare; exits 1 on a mismatch or a reboot in between
set -uo pipefail

S=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
SNAP="$S/docs/testing/wake-latest.txt"
ACTION=${1:-before}

stat=$(sysctl -n debug.hc_stat 2>/dev/null) || { echo "debug.hc_stat unavailable" >&2; exit 1; }
# kern.bootsessionuuid, not kern.boottime: the usec field of kern.boottime moves when the clock is
# stepped, which would read as a reboot that never happened.
boot=$(sysctl -n kern.bootsessionuuid 2>/dev/null) || boot=
boot=${boot:-$(sysctl -n kern.boottime | sed -E 's/.*\{ *sec = ([0-9]+).*/\1/')}
mode=$(sysctl -n debug.hc_mode 2>/dev/null || echo na)
power=$(sysctl -n debug.hc_power 2>/dev/null || echo na)
selftest=$(sysctl -n debug.hc_selftest 2>/dev/null || echo na)

case "$ACTION" in
  before)
    mkdir -p "$S/docs/testing"
    {
      echo "timestamp=$(date -u +%FT%TZ)"
      echo "boot=$boot"
      echo "mode=$mode"
      echo "power=$power"
      echo "selftest=$selftest"
      echo "stat=$stat"
    } >"$SNAP"
    echo "snapshot: $SNAP"
    echo "now sleep the machine, wake it, and run: tools/wake-check.sh after"
    ;;
  after)
    [ -f "$SNAP" ] || { echo "no snapshot; run 'tools/wake-check.sh before' first" >&2; exit 1; }
    old_boot=$(sed -n 's/^boot=//p' "$SNAP")
    old_mode=$(sed -n 's/^mode=//p' "$SNAP")
    old_stat=$(sed -n 's/^stat=//p' "$SNAP")
    fail=0
    if [ "$boot" != "$old_boot" ]; then
      echo "FAIL: the machine rebooted (boot id ${old_boot} -> ${boot}); this was not a wake"
      fail=1
    fi
    case "$stat" in
      state\ 1*) ;;
      *) echo "FAIL: state is not 1 after wake: $stat"; fail=1 ;;
    esac
    if [ "$mode" != "$old_mode" ]; then
      echo "NOTE: mode changed across the sleep cycle ($old_mode -> $mode)"
    fi
    # counters must not go backwards: that would mean the hook state was reset
    old_moved=$(sed -E 's/.*moved ([0-9]+).*/\1/' <<<"$old_stat")
    new_moved=$(sed -E 's/.*moved ([0-9]+).*/\1/' <<<"$stat")
    if [ "${old_moved:-0}" -gt "${new_moved:-0}" ] 2>/dev/null; then
      echo "FAIL: 'moved' went backwards ($old_moved -> $new_moved)"
      fail=1
    fi
    case "$selftest" in
      ok*) ;;
      *) echo "FAIL: selftest after wake: $selftest"; fail=1 ;;
    esac
    echo "before: $old_stat"
    echo "after : $stat"
    if [ "$fail" = 0 ]; then
      echo "PASS: state 1, selftest ok, counters monotonic across the sleep cycle"
      rm -f "$SNAP"
    fi
    exit "$fail"
    ;;
  *)
    echo "usage: $0 before|after" >&2
    exit 2
    ;;
esac
