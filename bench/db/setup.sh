#!/bin/sh
# Start private Postgres 16 and MySQL 8.0 instances for bench/db, data under $DIR (default build/dbdata).
# Durability is on in both and comparable: every commit is fsynced before it is acknowledged
# (Postgres fsync + synchronous_commit; InnoDB flush_log_at_trx_commit=1).  MySQL's binlog is off:
# it exists for replicas and point-in-time recovery, and one node with no replicas needs neither.
# Both get a 4 GB buffer pool, so a working set that fits in RAM is served from memory, as Pure's is.
# usage: bench/db/setup.sh [start|stop]   (Ubuntu 24.04: apt-get install postgresql-16 mysql-server libpq-dev libmysqlclient-dev)
set -e
DIR=${DIR:-$(pwd)/build/dbdata}; PG=/usr/lib/postgresql/16/bin
mkdir -p $DIR && chmod 755 $DIR
if [ "$1" = stop ]; then
  su postgres -c "$PG/pg_ctl -D $DIR/pg stop -m fast" || true
  mysqladmin -uroot --socket=$DIR/myrun/sock shutdown || true; exit 0; fi
if [ ! -d $DIR/pg ]; then
  mkdir -p $DIR/pg && chown postgres $DIR/pg && su postgres -c "$PG/initdb -D $DIR/pg -A trust -E UTF8 --locale=C" >/dev/null
  cat >> $DIR/pg/postgresql.conf <<C
listen_addresses = ''
unix_socket_directories = '$DIR/pg'
max_connections = 200
shared_buffers = 4GB
fsync = on
synchronous_commit = on
full_page_writes = on
wal_level = minimal
max_wal_senders = 0
max_wal_size = 8GB
checkpoint_timeout = 15min
C
fi
su postgres -c "$PG/pg_ctl -D $DIR/pg status" >/dev/null || su postgres -c "$PG/pg_ctl -D $DIR/pg -l $DIR/pg/log.txt -w start" >/dev/null
if [ ! -d $DIR/my ]; then
  mkdir -p $DIR/my $DIR/myrun $DIR/myrun/files && chown -R mysql $DIR/my $DIR/myrun
  cat > $DIR/my.cnf <<C
[mysqld]
datadir=$DIR/my
socket=$DIR/myrun/sock
pid-file=$DIR/myrun/pid
log-error=$DIR/myrun/log
secure-file-priv=$DIR/myrun/files
local-infile=1
skip-networking
skip-log-bin
max_connections=200
innodb_buffer_pool_size=4G
innodb_flush_log_at_trx_commit=1
innodb_flush_method=O_DIRECT
innodb_redo_log_capacity=2G
C
  mysqld --defaults-file=$DIR/my.cnf --user=mysql --initialize-insecure
fi
mysqladmin -uroot --socket=$DIR/myrun/sock ping >/dev/null 2>&1 || (mysqld --defaults-file=$DIR/my.cnf --user=mysql >/dev/null 2>&1 &)
for i in $(seq 60); do mysqladmin -uroot --socket=$DIR/myrun/sock ping >/dev/null 2>&1 && break; sleep 1; done
echo "postgres: host=$DIR/pg; mysql: socket=$DIR/myrun/sock"
