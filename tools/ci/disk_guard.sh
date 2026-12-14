#!/bin/sh
# Fail fast when a Mac runner is short of disk, before a build runs for an hour and dies with ENOSPC.
#   tools/ci/disk_guard.sh [internal_min_gb] [scratch_min_gb]      (defaults 10 and 50)
# Checks the internal disk (/System/Volumes/Data) and the build volume (/Volumes/Scratch) when present.
# DISK_GUARD_SKIP=1 turns it off. DISK_GUARD_FAKE_INTERNAL_GB / _SCRATCH_GB override the readings for tests.
[ "${DISK_GUARD_SKIP:-0}" = 1 ] && exit 0
int_min=${1:-10} scr_min=${2:-50}
free_gb() { df -k "$1" 2>/dev/null | awk 'NR==2{print int($4/1048576)}'; }
bad=0
check() { # name path min fake
  if [ -n "$4" ]; then gb=$4; elif [ -d "$2" ]; then gb=$(free_gb "$2"); else return 0; fi
  echo "disk guard: $1 has ${gb} GB free (needs ${3})"
  if [ "${gb:-0}" -lt "$3" ]; then
    echo "ERROR: $1 ($2) has ${gb} GB free, under the ${3} GB this build needs. Free space on the runner machine, then retry the job." >&2
    bad=1
  fi
}
check "internal disk" /System/Volumes/Data "$int_min" "${DISK_GUARD_FAKE_INTERNAL_GB:-}"
check "Scratch volume" /Volumes/Scratch "$scr_min" "${DISK_GUARD_FAKE_SCRATCH_GB:-}"
exit $bad
