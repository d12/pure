#!/bin/sh
# Deploy a release to every application server of a topology (docs/deploy-aws.md), from CI or a laptop with the aws CLI:
#   deploy/fleet.sh RELEASE_DIR s3://BUCKET/PREFIX          test, publish, canary, then the rest
#   deploy/fleet.sh --rollback VERSION s3://BUCKET/PREFIX   every server back to VERSION (still in the store)
# The application servers are the running instances tagged pure-role=app (PURE_ROLE to change the value); they need the
# SSM agent, the aws CLI, and read access to the store (the instance role).  Steps:
#   1. pure test on the release here (its results are a function of its code, so no node runs them again);
#   2. publish.sh: only files the store does not hold are uploaded;
#   3. with PURE_MIGRATE="--db COPY_DIR --primary H:P ..." `pure migrate` runs through the primary first, and with
#      PURE_DB_DEPLOY="--primary H:P ..." `pure db deploy` gives the primary the new program (docs/db-server.md);
#   4. the canary (the first server) fetches and activates it, serves for PURE_CANARY_S seconds (default 30) and must
#      still report `ok` with the new version and no more traps than PURE_CANARY_TRAPS (default 0);
#   5. every other server at once (each a swap of milliseconds, or a takeover), then the store's `live` pointer moves,
#      which is what new instances start with.
# A server that fails keeps (or goes back to) its previous release by itself (activate.sh); the run stops and says which.
set -eu
here=$(cd "$(dirname "$0")" && pwd); PURE=${PURE:-pure}; export AWS_PAGER=""
ROLE=${PURE_ROLE:-app}; NODE_DEPLOY=${PURE_NODE_DEPLOY:-/opt/pure/deploy}; CANARY_S=${PURE_CANARY_S:-30}; CANARY_TRAPS=${PURE_CANARY_TRAPS:-0}
rollback=""; [ "${1:-}" = --rollback ] && { rollback=${2:?usage: fleet.sh --rollback VERSION s3://BUCKET/PREFIX}; shift 2; set -- "" "$@"; }
rel=${1:-}; S=${2:?usage: fleet.sh RELEASE_DIR s3://BUCKET/PREFIX | fleet.sh --rollback VERSION s3://BUCKET/PREFIX}; S=${S%/}
say() { echo "fleet: $*" >&2; }
if [ -n "$rollback" ]; then v=$rollback; aws s3 cp --only-show-errors "$S/releases/$v" - >/dev/null || { say "no release $v in $S"; exit 1; }
else
  (cd "$rel" && $PURE test *.pure >/dev/null) || { say "the tests fail; nothing published"; exit 1; }
  v=$("$here/publish.sh" "$rel" "$S")
  [ -n "${PURE_MIGRATE:-}" ] && { (cd "$rel" && $PURE migrate *.pure $PURE_MIGRATE) || { say "pure migrate failed; no server changed"; exit 1; }; }
  [ -n "${PURE_DB_DEPLOY:-}" ] && { (cd "$rel" && $PURE db deploy *.pure $PURE_DB_DEPLOY) || { say "pure db deploy failed; no server changed"; exit 1; }; }
fi
ids=$(aws ec2 describe-instances --filters "Name=tag:pure-role,Values=$ROLE" Name=instance-state-name,Values=running --query 'Reservations[].Instances[].InstanceId' --output text | tr '\t' ' ')
[ -n "$ids" ] || { say "no running instance is tagged pure-role=$ROLE"; exit 1; }
# run a shell command on instances (SSM Run Command) and wait for each; prints "ID STATUS OUTPUT-LAST-LINE" per instance
run() { cmd=$1; shift
  cid=$(aws ssm send-command --document-name AWS-RunShellScript --instance-ids "$@" --parameters "commands=[\"$cmd\"]" --query Command.CommandId --output text)
  for id in "$@"; do i=0; while :; do
      st=$(aws ssm get-command-invocation --command-id "$cid" --instance-id "$id" --query Status --output text 2>/dev/null || echo Pending)
      case "$st" in Success|Failed|Cancelled|TimedOut) break;; esac; i=$((i + 1)); [ $i -gt 600 ] && { st=TimedOut; break; }; sleep 1; done
    q=StandardOutputContent; [ "$st" = Success ] || q=StandardErrorContent
    out=$(aws ssm get-command-invocation --command-id "$cid" --instance-id "$id" --query $q --output text 2>/dev/null | grep '[^[:space:]]' | tail -n 1)
    echo "$id $st $out"; done; }
health="$NODE_DEPLOY/health.sh"
traps() { printf '%s' "$1" | sed -n 's/.* traps \([0-9]*\) log-lines.*/\1/p'; }
fetch="$NODE_DEPLOY/fetch.sh $S $v"
set -- $ids; canary=$1; shift
say "$v: canary $canary"
r=$(run "$fetch" "$canary"); echo "$r" >&2
case "$r" in *" Success "*) ;; *) say "the canary did not take $v; it keeps its previous release. Nothing else changed."; exit 1;; esac
h0=$(run "$health" "$canary"); sleep "$CANARY_S"; h1=$(run "$health" "$canary")
case "$h1" in *" Success ok"*"version $v"*) ;; *) say "the canary is not healthy at $v after ${CANARY_S}s: $h1"; say "rolling it back"; run "$NODE_DEPLOY/rollback.sh" "$canary" >&2; exit 1;; esac
t0=$(traps "$h0"); t1=$(traps "$h1"); if [ $(( ${t1:-0} - ${t0:-0} )) -gt "$CANARY_TRAPS" ]; then
  say "the canary trapped $(( t1 - t0 )) calls in ${CANARY_S}s at $v (PURE_CANARY_TRAPS=$CANARY_TRAPS); rolling it back"; run "$NODE_DEPLOY/rollback.sh" "$canary" >&2; exit 1; fi
bad=0
if [ $# -gt 0 ]; then say "$v: $# more servers"; r=$(run "$fetch" "$@"); echo "$r" >&2; case "$r" in *" Failed "*|*" TimedOut "*|*" Cancelled "*) bad=1;; esac; fi
if [ $bad = 1 ]; then say "some servers did not take $v (above); they kept their previous release. The live pointer is unchanged."; exit 1; fi
printf '%s\n' "$v" | aws s3 cp --only-show-errors - "$S/live"
say "$v is live on $(( $# + 1 )) servers"
