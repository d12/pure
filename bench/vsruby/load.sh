#!/bin/sh
# Throughput and memory of one server (docs/vs-ruby.md): starts CMD, waits for GET / to answer, prints its memory
# idle, then for each path warms 2 s and loads 5 s with build/http_load (16 keep-alive connections), with the
# memory 3 s into the load.  usage: bench/vsruby/load.sh NAME PORT "PATHS" CMD...
N=$1; PORT=$2; PATHS=$3; shift 3
cd "$(dirname "$0")/../.."; [ -x build/http_load ] || cc -O2 -pthread -o build/http_load bench/http_load.c
setsid "$@" >/tmp/vsruby-server.log 2>&1 & S=$!
until curl -sf localhost:$PORT/ >/dev/null; do sleep 0.05; done; sleep 1
echo "$N idle: $(bench/vsruby/rss.sh $S)"
for p in $PATHS; do build/http_load $PORT $p 16 2 >/dev/null; printf '%s ' "$N"; build/http_load $PORT $p 16 5 & L=$!; sleep 3; R=$(bench/vsruby/rss.sh $S); wait $L; echo "   under load: $R"; done
kill -9 -$S; sleep 1
