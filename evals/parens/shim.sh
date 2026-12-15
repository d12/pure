#!/bin/bash
# build/pure in an evals/parens toolchain: runs the real compiler (pure.real) and appends each call, its exit code
# and the head of its stderr to $LOG, so the grader counts the paren errors a builder met without a transcript.
d=$(dirname "$(readlink -f "$0")"); e=$(mktemp)
"$d/pure.real" "$@" 2> >(tee "$e" >&2); rc=$?; sleep 0.05
{ printf '=== %s rc=%d cwd=%s :: %s\n' "$(date +%s)" "$rc" "$PWD" "$*"; head -c 1500 "$e"; echo; } >> "@LOG@"
rm -f "$e"; exit $rc
