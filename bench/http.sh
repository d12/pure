#!/bin/sh
# Requests/s of `pure serve` on framework/examples/web.pure against a Rack hello-world on Puma (single
# process) and on WEBrick, with bench/http_load.c (keep-alive, one request in flight per connection).
# Server and load generator share the machine, so absolute numbers are a floor.
# usage: bench/http.sh [CONNS] [SECS]
set -e
C=${1:-16}; S=${2:-5}
cd "$(dirname "$0")/.."
make -s build/pure; mkdir -p build; cc -O2 -pthread -o build/http_load bench/http_load.c
run() { name=$1; port=$2; shift 2; "$@" >/dev/null 2>&1 & pid=$!; sleep 2
  for p in $PATHS; do printf '%-34s ' "$name"; build/http_load $port $p $C $S; done; kill $pid; wait $pid 2>/dev/null || true; }
PATHS="/hello/world /users/42"
run "pure serve (1 worker)" 8081 build/pure serve lib/bytes.pure framework/http.pure framework/examples/web.pure main --frame http.framer --trap http.trap --port 8081
PATHS="/hello/world"
run "pure serve (2 workers)" 8084 build/pure serve lib/bytes.pure framework/http.pure framework/examples/web.pure main --frame http.framer --trap http.trap --port 8084 --workers 2
PATHS="/"
run "puma 8.2, 2 workers x 5 threads" 8085 puma -t 5:5 -w 2 -p 8085 bench/hello.ru
run "puma 8.2, 1 process, 5 threads" 8082 puma -t 5:5 -w 0 -p 8082 bench/hello.ru
run "webrick" 8083 rackup -s webrick -p 8083 bench/hello.ru
