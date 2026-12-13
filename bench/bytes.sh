#!/bin/sh
# Byte-heavy workload kernels (bench/bytes.pure): ns per operation, best of 5.  Each run is N/100 calls of
# 100 operations, each call from an empty arena (PURE_RUN_REPEAT), as served requests run: warm pages.
# usage: [KERNELS='find:200000 ...'] bench/bytes.sh [PURE...]   several binaries are interleaved run by run (A/B on a noisy machine)
cd "$(dirname "$0")/.."
[ $# -eq 0 ] && set -- build/pure
L=$(sed -n '1s/^; load: //p' bench/bytes.pure)
printf '| kernel | n |'; for p in "$@"; do printf ' %s |' "$p"; done; echo
for kn in ${KERNELS:-quote-plain:200000 quote-esc:100000 html-esc:100000 join20:20000 cat3:200000 slice:500000 fmt:500000 eq:500000 find:200000 parse:100000 render:200000}; do
  k=${kn%:*}; n=${kn#*:}; row="| $k | $n |"
  best=""; for p in "$@"; do eval "b_$(echo $p | tr -c 'a-zA-Z0-9' _)=999999999"; done
  for r in 1 2 3 4 5; do for p in "$@"; do v=$(echo $p | tr -c 'a-zA-Z0-9' _)
    t=$(PURE_RUN_REPEAT=$((n / 100)) PURE_CACHE=off $p run $L bench/bytes.pure $k 100 2>&1 >/dev/null | sed 's/.*run \([0-9.]*\) ms.*/\1/')
    eval "o=\$b_$v"; eval "b_$v=$(awk -v a=$o -v t=$t 'BEGIN{print (t<a)?t:a}')"; done; done
  for p in "$@"; do v=$(echo $p | tr -c 'a-zA-Z0-9' _); eval "o=\$b_$v"; row="$row $(awk -v t=$o -v n=$n 'BEGIN{printf "%.0f", t*1e6/n}') |"; done
  echo "$row"
done
