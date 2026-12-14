#!/bin/sh
# Proof-time sentinels: claims and an edit-loop session that once regressed from seconds to hours without anything
# failing (PRs 247/252 made app-no-5xx, app-signup-status and oidc-bad-token-never-signs-in hang; the Crux edit loop
# with proofs never finished).  Each runs cold (empty cache) under a budget several times its measured time.
# Run after changing src/smt.c, src/solver.c, src/theory.c or a lib/framework function many apps call (json, bytes,
# http).  `make proof-budget`; exits 1 on any miss.  No CI (rapid development phase): run it by hand.
PURE=${PURE:-build/pure}; bad=0
row() { # FILE CLAIM-PREFIX BUDGET-S
  f=$1; L=$(sed -n '1s/^; load: //p' $f); c=$(mktemp -d); s=$(date +%s.%N)
  out=$(PURE_CACHE=$c PURE_PROVE_ONLY=$2 timeout $3 $PURE prove $L $f 2>&1); r=$?; t=$(echo "$(date +%s.%N) - $s" | bc); rm -rf $c
  if [ $r = 124 ]; then echo "SLOW  $2: over the ${3} s budget ($f)"; bad=1
  elif echo "$out" | grep "^$2" | grep -qv ' proved \| bounded '; then echo "FAIL  $2: $(echo "$out" | grep "^$2" | grep -v ' proved ' | head -1)"; bad=1
  else printf 'ok    %-32s %6.1f s (budget %s s)\n' $2 $t $3; fi; }
row examples/app/feed.pure app-no-5xx 60
row examples/app/feed.pure app-signup-status 30
row framework/oidc.pure oidc-bad-token-never-signs-in 30
# the Crux edit loop with proofs on: 3 edits (an error message, an equivalent rewrite, the message restored)
f=apps/crux/test.pure; L=$(sed -n '1s/^; load: //p' $f); c=$(mktemp -d); e=$(mktemp); s=$(date +%s.%N)
python3 - apps/crux/crux.pure $e <<'PY'
import sys
src = open(sys.argv[1]).read()
def form(name):
    i = src.index('(def ' + name + ' '); d = 0; j = i; s = False; esc = False
    while True:
        ch = src[j]
        if s: esc, s = (False, s) if esc else (ch == '\\', ch != '"')
        elif ch == '"': s = True
        elif ch == ';':
            while src[j] != '\n': j += 1
        elif ch == '(': d += 1
        elif ch == ')':
            d -= 1
            if d == 0: return src[i:j + 1]
        j += 1
a, b = form('api-send'), form('day-of')
a2 = a.replace('"send_date must be valid date"', '"send_date must be a valid date"')
b2 = b.replace('(if (== t (pg.none)) (pg.none) (time.days t))', '(if (!= t (pg.none)) (time.days t) (pg.none))')
assert a2 != a and b2 != b, 'edit anchors moved: update tests/proof-budget.sh'
open(sys.argv[2], 'w').write(a2 + '\n' + b2 + '\n' + a + '\n')
PY
[ $? = 0 ] || { echo "FAIL  crux edit loop: could not build the edits"; exit 1; }
PURE_CACHE=$c timeout 60 $PURE session $L $f $e > /dev/null 2>&1; r=$?; t=$(echo "$(date +%s.%N) - $s" | bc); rm -rf $c $e
if [ $r = 124 ]; then echo "SLOW  crux edit loop with proofs: over the 60 s budget"; bad=1
elif [ $r != 0 ]; then echo "FAIL  crux edit loop with proofs: exit $r"; bad=1
else printf 'ok    %-32s %6.1f s (budget 60 s)\n' "crux edit loop with proofs" $t; fi
exit $bad
