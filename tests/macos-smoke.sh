#!/bin/sh
# One-shot confirmation that pure builds and runs natively on this machine (written for an Apple
# silicon Mac; also runs on Linux).  Each step prints PASS or FAIL; the exit status is the number of
# failures.  Run from the repository root: sh tests/macos-smoke.sh   (docs/macos.md explains each step)
# SKIP_HEAVY=1 skips the 1M-key database checks (several minutes with F_FULLFSYNC on macOS).
cd "$(dirname "$0")/.." || exit 1
T=$(mktemp -d "${TMPDIR:-/tmp}/pure-smoke.XXXXXX"); export PURE_CACHE="$T/cache"; fails=0
step() { name=$1; shift; if out=$("$@" 2>&1); then echo "PASS  $name"; else echo "FAIL  $name"; echo "$out" | tail -15 | sed 's/^/      /'; fails=$((fails + 1)); fi; }
port() { echo $((20000 + $$ % 20000 + $1)); }
stop() { pkill -P $S 2>/dev/null; kill $S 2>/dev/null; wait $S 2>/dev/null; sleep 0.2; }
waitport() { i=0; while ! curl -s -o /dev/null "localhost:$1/" && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done; }

echo "== $(uname -sm), $(cc --version 2>&1 | head -1)"
step "make (build/pure)"                make -s
step "binary is native"                 sh -c 'file build/pure; file build/pure | grep -q "arm64\|aarch64\|x86-64"'
step "test basics (JIT, MAP_JIT path)"  sh -c "build/pure test examples/basics.pure > $T/t1 && grep -q ' 0 failed' $T/t1"
step "test again from the code pack"    sh -c "build/pure test examples/basics.pure > $T/t2 && grep -q 'from pack' $T/t2 && ! grep -q '(0 from pack)' $T/t2"
for f in examples/data.pure examples/records.pure examples/sums.pure examples/inline.pure examples/db.pure examples/fixture.pure lib/bytes.pure; do
  step "test $f"                        sh -c "build/pure test \$(sed -n '1s/^; load: //p' $f) $f > $T/t && grep -q ' 0 failed' $T/t"
done
step "test csv (loads lib/)"            sh -c "build/pure test lib/bytes.pure lib/ints.pure examples/csv.pure > $T/t && grep -q ' 0 failed' $T/t"
step "prove basics (own solver)"        sh -c "build/pure prove examples/basics.pure > $T/p; cat $T/p; grep -q ' proved ' $T/p && ! grep -v '^wrong-' $T/p | grep -v ' proved '"
step "prove records"                    sh -c "build/pure prove examples/records.pure > $T/p; cat $T/p; grep -q ' proved ' $T/p && ! grep -v '^wrong-' $T/p | grep -v '^bounded-' | grep -v ' proved '"
step "session (edit loop)"              sh -c "build/pure session examples/basics.pure examples/basics.edits > $T/s; cat $T/s; grep -q 'selection sound on every edit' $T/s"
step "run send-points 2 1"              sh -c "r=\$(build/pure run examples/basics.pure send-points 2 1) && test \"\$r\" = 350"
step "build native executable"          build/pure build examples/basics.pure send-points -o "$T/send-points"
case "$(uname -sm)" in
  "Darwin arm64"|"Linux aarch64") step "run built executable" sh -c "test \"\$($T/send-points 2 1)\" = 350 && test \"\$($T/send-points -3 2)\" = \"\$(build/pure run examples/basics.pure send-points -3 2 2>/dev/null)\"";;
  *) echo "SKIP  run built executable (not an ARM64 host)";;
esac
[ "$(uname -s)" = Darwin ] && step "codesign accepts the Mach-O" codesign -v -v "$T/send-points"

P=$(port 1); build/pure serve lib/bytes.pure framework/http.pure framework/examples/web.pure main --frame http.framer --trap http.trap --port "$P" --workers 2 > "$T/serve.log" 2>&1 & S=$!; waitport "$P"
step "serve web.pure, 2 workers (kqueue)" sh -c "curl -s localhost:$P/ > $T/h && grep -q Welcome $T/h && for i in 1 2 3 4 5 6 7 8; do curl -s localhost:$P/ > /dev/null || exit 1; done || { cat $T/serve.log; exit 1; }"
stop
P=$(port 2); build/pure serve lib/bytes.pure framework/http.pure examples/db.pure main --frame http.framer --trap http.trap --port "$P" --workers 2 --db "$T/db" > "$T/db.log" 2>&1 & S=$!; waitport "$P"
step "serve db.pure --db, 2 workers (shared mutex)" sh -c "curl -s -X POST -d ann localhost:$P/users > $T/c && test \"\$(cat $T/c)\" = 1 && curl -s -X POST -d bob localhost:$P/users > $T/c && test \"\$(cat $T/c)\" = 2 || { cat $T/db.log; exit 1; }"
stop
P=$(port 3); build/pure serve lib/bytes.pure framework/http.pure examples/db.pure main --frame http.framer --trap http.trap --port "$P" --db "$T/db" > "$T/db2.log" 2>&1 & S=$!; waitport "$P"
step "database survives a restart"      sh -c "curl -s -X POST -d cy localhost:$P/users > $T/c && test \"\$(cat $T/c)\" = 3 || { cat $T/db2.log $T/c; exit 1; }"
stop
step "backup export + restore"          sh -c "build/pure backup export $T/db -o $T/full.bk && build/pure backup verify $T/full.bk && build/pure backup restore $T/full.bk -o $T/db3"
step "blake3 vectors"                   make -s blake3-check
if [ -z "$SKIP_HEAVY" ]; then
  step "dbfile-check (durable commits, crash recovery)" make -s dbfile-check
  step "dbstore-check (kill -9, concurrent workers)"    make -s dbstore-check
fi
rm -rf "$T"; echo "== $fails failed"; exit $fails
