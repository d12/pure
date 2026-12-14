#!/bin/bash
# Data bigger than RAM: rerun the mixes on the data sets bench/db/run.sh left in build/dbdata, with each
# server inside a memory cgroup (v1; page cache counts against the limit) of MEM bytes, well below the
# data size, and a buffer pool that fits inside it.  Reads that miss memory go to the disk.
# usage: MEM=2G U=1000000 SECS=20 bench/db/bigdata.sh [pure] [pg] [my]
set -u
cd "$(dirname "$0")/../.."
U=${U:-1000000}; SECS=${SECS:-20}; WARM=${WARM:-20}; MEM=${MEM:-2G}; W=${PURE_WORKERS:-3}; D=$PWD/build/dbdata; PG=/usr/lib/postgresql/16/bin
CG=/sys/fs/cgroup/memory$(grep ':memory:' /proc/self/cgroup | cut -d: -f3)/dbbench
mkdir -p $CG && echo $MEM > $CG/memory.limit_in_bytes || exit 1
L="taskset -c 3 build/dbload"
incg() { echo $BASHPID > $CG/cgroup.procs; exec "$@"; }
runs() { $L run $1 $U read 16 $WARM >/dev/null; for m in read write; do $L run $1 $U $m 16 $SECS | grep RESULT | sed "s/\$/ mem=$MEM/"; done
  echo "peak_bytes=$(cat $CG/memory.max_usage_in_bytes) failcnt=$(cat $CG/memory.failcnt)"; echo 0 > $CG/memory.max_usage_in_bytes; }
sync; echo 3 > /proc/sys/vm/drop_caches 2>/dev/null
for e in ${*:-pure pg my}; do case $e in
pure)
  echo "== pure, $MEM"; (incg taskset -c 0-2 build/pure serve lib/bytes.pure framework/http.pure bench/db/app.pure main --frame http.framer --trap http.trap --port 8090 --db $D/pure --workers $W >>$D/pure.log 2>&1 &)
  until curl -sf localhost:8090/c >/dev/null; do sleep 0.05; done; runs pure
  pkill -f '[b]uild/pure serve'; while pgrep -x pure >/dev/null; do sleep 0.05; done ;;
pg)
  echo "== postgres, $MEM, shared_buffers 512MB"
  (incg su postgres -c "taskset -c 0-2 $PG/pg_ctl -D $D/pg -l $D/pg/log.txt -o '-c shared_buffers=512MB' -w start" >/dev/null); runs pg:$D/pg
  su postgres -c "$PG/pg_ctl -D $D/pg stop -m fast" >/dev/null ;;
my)
  echo "== mysql, $MEM, buffer pool 512MB"
  (incg taskset -c 0-2 mysqld --defaults-file=$D/my.cnf --user=mysql --innodb-buffer-pool-size=512M >/dev/null 2>&1 &)
  until mysqladmin -uroot --socket=$D/myrun/sock ping >/dev/null 2>&1; do sleep 0.1; done; runs my:$D/myrun/sock
  mysqladmin -uroot --socket=$D/myrun/sock shutdown; while pgrep -x mysqld >/dev/null; do sleep 0.2; done ;;
esac; done
