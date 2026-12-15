#!/bin/bash
# EXPERIMENT: build/pure for the Rust-like surface: each FILE.pr argument is translated (tools/prs.py) to .FILE.pure beside it,
# the real compiler runs on that, and messages name FILE.pr again. Logs like shim.sh.
d=$(dirname "$(readlink -f "$0")"); e=$(mktemp); args=(); rc=0; sub=()
for a in "$@"; do
  if [[ "$a" == *.pr ]]; then g="$(dirname "$a")/.$(basename "${a%.pr}").pure"
    python3 "$d/../tools/prs.py" "$a" "$g" 2>>"$e" || rc=1; args+=("$g"); sub+=(-e "s#$(dirname "$a")/\.$(basename "${a%.pr}")\.pure#$a#g" -e "s#\.$(basename "${a%.pr}")\.pure#$(basename "$a")#g")
  else args+=("$a"); fi
done
if [ $rc = 0 ]; then
  if [ ${#sub[@]} -gt 0 ]; then "$d/pure.real" "${args[@]}" 2> >(sed -u "${sub[@]}" | tee -a "$e" >&2) | sed -u "${sub[@]}"; rc=${PIPESTATUS[0]}
  else "$d/pure.real" "${args[@]}" 2> >(tee -a "$e" >&2); rc=$?; fi
else cat "$e" >&2; fi
sleep 0.05
{ printf '=== %s rc=%d cwd=%s :: %s\n' "$(date +%s)" "$rc" "$PWD" "$*"; head -c 1500 "$e"; echo; } >> "@LOG@"
rm -f "$e"; exit $rc
