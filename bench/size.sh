#!/bin/sh
# Code size: bytes of machine code for the 17 kernel functions, Pure versus gcc's .text
# (kernels only, no main; unwind tables and CET padding off). ARM64 columns need gcc-aarch64-linux-gnu.
set -e
cd "$(dirname "$0")/.."
make -s
FNS="nested is-prime primes c8 c7 c6 c5 c4 c3 c2 c1 chain collatz-len collatz upper count-byte strings"
x=0; a=0
for f in $FNS; do o=$(build/pure disasm bench/kernels.pure $f)
  x=$((x + $(echo "$o" | awk '/x86-64/{print $3+0}'))); a=$((a + $(echo "$o" | awk '/arm64/{print $3+0}'))); done
echo "| compiler | x86-64 bytes | ARM64 bytes |"
echo "|---|---:|---:|"
echo "| Pure | $x | $a |"
text() { $1 $2 -DKERNELS_ONLY -fno-asynchronous-unwind-tables -c -o /tmp/pure_size.o bench/kernels.c && size -A /tmp/pure_size.o | awk '/^.text/{print $2}'; }
for O in -O0 -O2 -Os "-O2 -DNOINLINE" "-Os -DNOINLINE"; do
  ax=-; command -v aarch64-linux-gnu-gcc >/dev/null && ax=$(text aarch64-linux-gnu-gcc "$O")
  echo "| gcc $O | $(text "gcc -fcf-protection=none" "$O") | $ax |"
done
