#!/bin/sh
# Speed benchmark: the same four kernels in Pure, C, Ruby, Python and Node.
# Times are in-process kernel times in ms (no process start, no compile), best of up to 3 runs
# (a single run when one takes over 2 s). Every implementation must return the same result.
# Usage: bench/run.sh [RUBY]   RUBY must be built with YJIT, e.g. /opt/ruby-3.3.6-yjit/bin/ruby
set -e
cd "$(dirname "$0")/.."
make -s
B=build/bench; mkdir -p $B
gcc -O0 -o $B/k-O0 bench/kernels.c
gcc -O2 -o $B/k-O2 bench/kernels.c
gcc -O2 -DNOINLINE -o $B/k-O2ni bench/kernels.c
RUBY=${1:-ruby}
time_pure() { build/pure run bench/kernels.pure "$1" "$2" 2>&1 >/dev/null | sed 's/.*run \([0-9.]*\) ms.*/\1/'; }
res_pure() { build/pure run bench/kernels.pure "$1" "$2" 2>/dev/null; }
best() { # impl kernel n -> "result ms"
  b=""; r=""
  for i in 1 2 3; do
    case "$1" in
      pure) r=$(res_pure $2 $3); t=$(time_pure $2 $3) ;;
      *) out=$(eval "$1" $2 $3); r=$(echo "$out" | cut -f1); t=$(echo "$out" | cut -f2) ;;
    esac
    b=$(awk -v a="$b" -v t="$t" 'BEGIN{ if (a == "" || t < a) print t; else print a }')
    awk -v t="$t" 'BEGIN{ exit !(t > 2000) }' && break
  done
  echo "$r $b"
}
IMPLS="pure|$B/k-O0|$B/k-O2|$B/k-O2ni|$RUBY bench/kernels.rb|$RUBY --yjit bench/kernels.rb|python3 bench/kernels.py|node bench/kernels.js"
NAMES="Pure|C -O0|C -O2|C -O2 noinline|Ruby|Ruby YJIT|Python|Node"
echo "| kernel | $(echo "$NAMES" | sed 's/|/ | /g') |"
echo "|---$(echo "$NAMES" | sed 's/[^|]*/---:/g; s/^/|/')|"
for kn in "nested 10000" "primes 1000000" "chain 10000000" "collatz 1000000" "strings 100000000"; do
  set -- $kn; row="| $1 $2"; ref=""
  IFS='|'; for impl in $IMPLS; do unset IFS
    set -- $(best "$impl" $kn); [ -z "$ref" ] && ref=$1
    [ "$1" = "$ref" ] || { echo "result mismatch for $impl $kn: $1 vs $ref" >&2; exit 1; }
    row="$row | $2"; IFS='|'
  done; unset IFS
  echo "$row |"
done
