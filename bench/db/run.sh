#!/bin/bash
# The whole bench/db comparison, one engine at a time (so each has the machine's memory to itself):
# load, check that answers match, read- and write-heavy mixes at 1 and 16 connections, durable and not,
# storage size, crash recovery.  Servers run on CPUs 0-2 and the load generator on CPU 3.  Each engine
# gets a discarded WARM-second warm-up run after loading, so every one starts from a warm cache.
# Pure runs `pure serve --db` (durable: fdatasync per commit, group commit) with PURE_WORKERS workers.
# usage: U=1000000 SECS=20 bench/db/run.sh [pure] [pure-remote] [pg] [my]   (pure-remote: PURE_READS=stale for --stale-reads)     (needs bench/db/setup.sh's packages)
set -u
cd "$(dirname "$0")/../.."
U=${U:-1000000}; SECS=${SECS:-20}; WARM=${WARM:-20}; W=${PURE_WORKERS:-3}; D=$PWD/build/dbdata; PG=/usr/lib/postgresql/16/bin
ENGINES=${*:-pure pg my}
make -s build/pure >/dev/null 2>&1 || make -s
gcc -O2 -pthread -o build/dbload bench/db/dbload.c -I/usr/include/postgresql -lpq $(mysql_config --cflags --libs) || exit 1
L="taskset -c 3 build/dbload"
say() { echo "== $*"; }
runs() { # backend, durable label
  [ "$2" = off ] || $L run $1 $U read 16 $WARM >/dev/null
  for m in read write; do for c in 1 16; do $L run $1 $U $m $c $SECS | grep RESULT | sed "s/\$/ durability=$2/"; done; done; }
pg_up() { su postgres -c "taskset -c 0-2 $PG/pg_ctl -D $D/pg -l $D/pg/log.txt -w start" >/dev/null; }
pg_down() { su postgres -c "$PG/pg_ctl -D $D/pg stop -m fast" >/dev/null 2>&1; }
my_up() { (taskset -c 0-2 mysqld --defaults-file=$D/my.cnf --user=mysql >/dev/null 2>&1 &); for i in $(seq 600); do mysqladmin -uroot --socket=$D/myrun/sock ping >/dev/null 2>&1 && return; sleep 0.1; done; }
my_down() { mysqladmin -uroot --socket=$D/myrun/sock shutdown >/dev/null 2>&1; while pgrep -x mysqld >/dev/null; do sleep 0.2; done; }
recover() { # backend, how to kill, how to restart, how to probe
  $L run $1 $U write 16 10 >/dev/null 2>&1 & sleep 6; eval "$2"; wait
  local t0=$(date +%s.%N); eval "$3"; until eval "$4" >/dev/null 2>&1; do sleep 0.01; done
  echo "recovery_s=$(echo "$(date +%s.%N) - $t0" | bc)"; }
bench/db/setup.sh >/dev/null; pg_down; my_down
for e in $ENGINES; do case $e in
pure)
  say "pure: U=$U workers=$W load=${PURE_LOAD:-http}"
  pure_up() { (taskset -c 0-2 build/pure serve lib/bytes.pure framework/http.pure bench/db/app.pure main --frame http.framer --trap http.trap --port 8090 --db $D/pure --workers $W >>$D/pure.log 2>&1 &); until curl -sf localhost:8090/c >/dev/null; do sleep 0.01; done; }
  pkill -f '[b]uild/pure serve'; sleep 0.3; rm -rf $D/pure $D/pure-import; mkdir -p $D/pure
  # the COPY counterpart: the same data set as sorted-on-import entries, written bottom-up as a new database
  t0=$(date +%s.%N); build/dbload kv pure $U | taskset -c 0-2 build/pure backup import - -o $D/pure-import
  echo "import_s=$(echo "$(date +%s.%N) - $t0" | bc) import_bytes=$(du -sb $D/pure-import | cut -f1)"
  # PURE_LOAD=import serves the imported file; otherwise the data set is loaded through the handler over HTTP
  if [ "${PURE_LOAD:-http}" = import ]; then rm -rf $D/pure; mv $D/pure-import $D/pure; pure_up
  else rm -rf $D/pure-import; pure_up; t0=$(date +%s.%N); $L load pure $U; echo "http_load_s=$(echo "$(date +%s.%N) - $t0" | bc)"; fi
  $L check pure $U 3000 | tail -1
  echo "file_bytes=$(du -sB1 $D/pure | cut -f1) rss_kb_per_worker=$(ps -o rss= -p $(pgrep -f '[b]uild/pure serve' | head -1))"
  runs pure fsync
  echo "file_bytes_after_runs=$(du -sB1 $D/pure | cut -f1) (on disk; the file has holes) apparent=$(du -sb $D/pure | cut -f1)"
  recover pure "pkill -9 -f '[b]uild/pure serve'; while pgrep -x pure >/dev/null; do sleep 0.05; done" "pure_up" "curl -sf localhost:8090/u/1"
  pkill -f '[b]uild/pure serve' ;;
pure-remote)
  # the same data served over the network (docs/db-server.md): a primary (pure db serve, running conflicting
  # transactions itself with --app) and one application server on a local copy, both on CPUs 0-2
  say "pure-remote: U=$U workers=$W reads=${PURE_READS:-linearizable}"
  pkill -f '[b]uild/pure (serve|db)'; sleep 0.3; rm -rf $D/pure $D/pure-copy; mkdir -p $D
  t0=$(date +%s.%N); build/dbload kv pure $U | taskset -c 0-2 build/pure backup import - -o $D/pure >/dev/null
  echo "import_s=$(echo "$(date +%s.%N) - $t0" | bc)"
  APP="lib/bytes.pure framework/http.pure bench/db/app.pure"
  (taskset -c 0-2 build/pure db serve --db $D/pure --app $APP >>$D/pure.log 2>&1 &); sleep 1
  t0=$(date +%s.%N)
  (taskset -c 0-2 build/pure serve $APP main --frame http.framer --trap http.trap --port 8090 --db $D/pure-copy --primary 127.0.0.1:5433 --workers $W $([ "${PURE_READS:-}" = stale ] && echo --stale-reads) >>$D/pure.log 2>&1 &)
  until curl -sf localhost:8090/c >/dev/null; do sleep 0.01; done; echo "copy_s=$(echo "$(date +%s.%N) - $t0" | bc)"
  $L check pure $U 3000 | tail -1
  runs pure fsync
  pkill -f '[b]uild/pure (serve|db)' ;;
pg)
  say "postgres: U=$U"; pg_up
  $L load pg:$D/pg $U 2>&1 | grep -v NOTICE; $L check pg:$D/pg $U 3000 | tail -1
  psql -h $D/pg -U postgres -d bench -Atc "select 'db_bytes=' || pg_database_size('bench')"; echo "wal_bytes=$(du -sb $D/pg/pg_wal | cut -f1)"
  runs pg:$D/pg fsync; NOSYNC=1 runs pg:$D/pg off
  recover pg:$D/pg "kill -9 \$(head -1 $D/pg/postmaster.pid)" "rm -f $D/pg/postmaster.pid; pg_up" "psql -h $D/pg -U postgres -d bench -Atc 'select 1'"
  grep -E "redo (starts|done)" $D/pg/log.txt | tail -2
  pg_down ;;
my)
  say "mysql: U=$U"; my_up
  MYFILES=$D/myrun/files $L load my:$D/myrun/sock $U; $L check my:$D/myrun/sock $U 3000 | tail -1
  mysql -uroot --socket=$D/myrun/sock -N -e "select concat('db_bytes=', sum(data_length + index_length)) from information_schema.tables where table_schema = 'bench'"
  echo "datadir_bytes=$(du -sb $D/my | cut -f1)"
  runs my:$D/myrun/sock fsync
  mysql -uroot --socket=$D/myrun/sock -e "set global innodb_flush_log_at_trx_commit = 2"; runs my:$D/myrun/sock off
  mysql -uroot --socket=$D/myrun/sock -e "set global innodb_flush_log_at_trx_commit = 1"
  recover my:$D/myrun/sock "pkill -9 -x mysqld; while pgrep -x mysqld >/dev/null; do sleep 0.05; done" "my_up" "mysql -uroot --socket=$D/myrun/sock -e 'select 1' bench"
  my_down ;;
esac; done
