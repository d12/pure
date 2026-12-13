#!/bin/sh
# Memory of a server: over a process and its descendants, the sum of PSS (shared pages split between the processes
# that map them, so copy-on-write workers are not counted twice) and the largest RSS, in MB.
# usage: bench/vsruby/rss.sh PID
all() { echo $1; for c in $(pgrep -P $1); do all $c; done; }
for p in $(all $1); do echo "$(awk '/^Pss:/{print $2}' /proc/$p/smaps_rollup) $(awk '/^Rss:/{print $2}' /proc/$p/smaps_rollup)"; done |
  awk '{s+=$1; if ($2>m) m=$2} END {printf "PSS total %.1f MB, largest RSS %.1f MB, %d processes\n", s/1024, m/1024, NR}'
