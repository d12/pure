#!/bin/sh
# pure prove on each FILE (with its "; load:" line), held to make prove's rules: claims named wrong-* must be refuted,
# bounded-* proved or bounded, every other claim proved.   tests/prove-check.sh FILE...   (PURE: the binary)
P=${PURE:-build/pure}
for f; do echo "== $f"
  out=$($P prove $(sed -n '1s/^; load: //p' $f) $f || true); echo "$out"
  if echo "$out" | grep -v '^wrong-' | grep -v '^bounded-' | grep -qv ' proved '; then echo "unexpected proof result in $f"; exit 1; fi
  if echo "$out" | grep '^bounded-' | grep -qv ' bounded \| proved '; then echo "a bounded-* claim was neither proved nor bounded in $f"; exit 1; fi
  if echo "$out" | grep '^wrong-' | grep -qv ' REFUTED '; then echo "a wrong-* claim was not refuted in $f"; exit 1; fi
done
