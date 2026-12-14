#!/bin/sh
# Bounded memory-safety proofs of the shipped C (src/pure.c, unchanged) with CBMC: make verify.
# Each harness #includes the whole unity build; goto-instrument drops what it does not reach.
# CBMC_SOLVER=--z3 runs the same proofs on Z3 instead of CBMC's built-in SAT solver.
set -e
here=$(cd "$(dirname "$0")" && pwd); out=${VERIFY_OUT:-$here/../../build/verify}; mkdir -p "$out"
CHECKS="--bounds-check --pointer-check --pointer-overflow-check --unwinding-assertions"
prove() { # name, goto-cc flags, goto-instrument flags, cbmc flags
    b=$out/$1; t0=$(date +%s)
    goto-cc -DPURE_NO_SIMD -DPURE_OWN_CRYPTO $2 --function harness -o $b.goto "$here/$1.c" "$here/libc.c"
    goto-instrument $3 $b.goto $b.r.goto >/dev/null
    goto-instrument --drop-unused-functions $b.r.goto $b.i.goto >/dev/null
    if cbmc $b.i.goto $CHECKS $4 $CBMC_SOLVER > $b.log 2>&1; then r=proved; else r="NOT PROVED (see $b.log)"; fi
    echo "$1: $r, $(grep -oE '[0-9]+ of [0-9]+ failed' $b.log), $(( $(date +%s) - t0 )) s"; [ "$r" = proved ]
}
prove db_keys "-DKL=12" "" "--unwind 17 --object-bits 10"
# Open benchmarks, not yet provable at any useful bound (docs/verify.md): http_process.c (removed: the C HTTP parser it targeted is now Pure, docs/architecture.md; was whole process()
# on the current parser: SAT out of memory, Z3 rejects CBMC's SMT2) and db_leaf.c (tree operations).
