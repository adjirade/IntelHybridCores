#!/usr/bin/env bash
# Record every boot and flag a probable boot loop (plan 1.3). Deliberately userspace: the kernel side
# never writes NVRAM, so a bug here can cost a log line but not a boot.
#
# A boot that lasted less than HC_MIN_UPTIME seconds warns once, on the next boot. The lifetime is
# the gap between two boot epochs; the uptime column is only how long the machine had been up when
# this daemon wrote the line, which is a few seconds on every boot and says nothing about the length
# of the previous one.
# Installed by tools/install-persist.sh as org.intelhybridcores.bootlog.
set -uo pipefail

LOG="${HC_BOOTLOG:-/var/log/intelhybridcores-boots.log}"
MIN_UPTIME="${HC_MIN_UPTIME:-180}"

now=$(date -u +%FT%TZ)
# Anchor on the literal "{ sec = ": a greedy match would pick up "usec = " instead.
bootepoch=$(sysctl -n kern.boottime 2>/dev/null | sed -E 's/.*\{ *sec = ([0-9]+).*/\1/')
case "$bootepoch" in
  ''|*[!0-9]*) echo "cannot read kern.boottime" >&2; exit 1 ;;
esac
up=$(( $(date +%s) - bootepoch ))
if [ "$up" -lt 0 ] || [ "$up" -gt 31536000 ]; then
  echo "implausible uptime ${up}s from boottime ${bootepoch}; not recording" >&2
  exit 1
fi

# The last recorded boot, not the last line: the file can end with a WARNING row, which has no boot
# epoch in column 2. Picking the last row with a numeric epoch keeps the check working after a warn.
prev_epoch=""
if [ -f "$LOG" ]; then
  prev_line=$(awk -F, '$2 ~ /^[0-9]+$/ { line = $0 } END { if (line != "") print line }' "$LOG")
  prev_epoch=$(printf '%s\n' "$prev_line" | cut -d, -f2)
  case "$prev_epoch" in
    ''|*[!0-9]*) prev_epoch="" ;;
  esac
fi

ver=$(sysctl -n debug.hc_kver 2>/dev/null || echo "kext-not-loaded")
printf '%s,%s,%s,%s\n' "$now" "$bootepoch" "$up" "$ver" >>"$LOG"

if [ -n "$prev_epoch" ] && [ "$bootepoch" -gt "$prev_epoch" ]; then
  last=$(( bootepoch - prev_epoch ))
  if [ "$last" -lt "$MIN_UPTIME" ]; then
    msg="previous boot lasted only ${last}s (< ${MIN_UPTIME}s): possible boot loop"
    printf '%s,WARNING,%s\n' "$now" "$msg" >>"$LOG"
    logger -t hc-boot "$msg; kext=$ver"
    echo "$msg"
    exit 0
  fi
fi
echo "boot recorded: uptime ${up}s, kext=$ver"
