#!/bin/sh
# Proof-time sentinels: claims and an edit-loop session that once regressed from seconds to hours without anything
# failing (PRs 247/252 made app-no-5xx, app-signup-status and oidc-bad-token-never-signs-in hang; the Crux edit loop
# with proofs never finished), and the slowest claims of the 16 files whose proofs did not finish (December 2026).  Each runs cold (empty cache) under a budget several times its measured time.
# Run after changing src/smt.c, src/solver.c, src/theory.c or a lib/framework function many apps call (json, bytes,
# http).  `make proof-budget`; exits 1 on any miss.  No CI (rapid development phase): run it by hand.
PURE=${PURE:-build/pure}; bad=0
row() { # FILE CLAIM-PREFIX BUDGET-S [SOLVER]
  f=$1; L=$(sed -n '1s/^; load: //p' $f); c=$(mktemp -d); s=$(date +%s.%N)
  out=$(PURE_SOLVER=${4:-auto} PURE_CACHE=$c PURE_PROVE_ONLY=$2 timeout $3 $PURE prove $L $f 2>&1); r=$?; t=$(echo "$(date +%s.%N) - $s" | bc); rm -rf $c
  if [ $r = 124 ]; then echo "SLOW  $2: over the ${3} s budget ($f)"; bad=1
  elif echo "$out" | grep "^$2" | grep -qv ' proved \| bounded '; then echo "FAIL  $2: $(echo "$out" | grep "^$2" | grep -v ' proved ' | head -1)"; bad=1
  else printf 'ok    %-32s %6.1f s (budget %s s)\n' $2 $t $3; fi; }
row examples/app/feed.pure app-no-5xx 60
row examples/app/feed.pure app-signup-status 30
row framework/oidc.pure oidc-bad-token-never-signs-in 30
# a typed table's round trip through a second bytes field: 10-20 s and only bounded before the own solver kept ranges
row examples/app/feed.pure bounded-user-v1.codec-pw 20
row lib/turnstile.pure turnstile-only-passed-is-ok 30     # contract molds: over 120 s each before PR 299
row lib/gmail.pure gmail-5xx-maybe-sent 20                 # decided by the guard's range alone (14 s by search luck)
row lib/jobs.pure jobs-lost-lease-noop 10                  # 25-32 s, then 6 s; 19 ms once compared with bytes-same
row framework/ui.pure bounded-ui-event-kind-has-no-tab 20  # bounded-*: no Z3 on the full attempts (20-80 s)
row lib/math.pure math-popcount-complement 10              # unknown before the negated-bit rewrite
row examples/fold.pure fold-count-at-most-all 20         # rank/count bounds as axioms; inference queries 2 s, no Z3 (31 s)
row examples/app/feed.pure storage 10                     # 38 s: Z3 fed every definition after a fallback; lost-lease via bytes.eq
exit $bad
