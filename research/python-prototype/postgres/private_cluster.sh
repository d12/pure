#!/usr/bin/env bash
# A second, private Postgres 15 cluster (default durability: fsync=on, synchronous_commit=on, full_page_writes=on)
# on port 5544 inside the dev container, so settings the shared dev cluster can't change without a restart
# (fsync, shared_preload_libraries, wal_level) can be measured. Data dir is in the container's /tmp, not the repo.
#   bin/docker-dev experiments/exact-tests/postgres/private_cluster.sh start|stop|destroy
set -euo pipefail
D=/tmp/hermetic_pg; PORT=5544
as_pg() { su postgres -s /bin/bash -c "$*"; }
case "${1:-start}" in
  start)
    if [ ! -f $D/PG_VERSION ]; then
      mkdir -p $D && chown postgres:postgres $D && chmod 700 $D
      as_pg "initdb -D $D -U postgres --auth=trust --encoding=UTF8 >/dev/null"
      printf "listen_addresses = '127.0.0.1'\nshared_preload_libraries = 'pg_stat_statements,auto_explain'\nwal_level = logical\nautovacuum = off\n" >> $D/postgresql.conf
    fi
    pg_isready -q -h 127.0.0.1 -p $PORT || as_pg "pg_ctl -D $D -l $D/log -o '-p $PORT' -w start >/dev/null"
    psql -qX -h 127.0.0.1 -p $PORT -U postgres -d postgres -c "do \$\$ begin if not exists (select from pg_roles where rolname = 'rails') then create role rails with superuser login password 'password'; end if; end \$\$;"
    cd "$(dirname "$0")"; . ./env.sh; export PGPORT=$PORT
    if ! psql -qXAtd postgres -c "select 1 from pg_database where datname='hermetic_tpl_seed'" | grep -q 1; then
      for n in empty seed; do
        psql -qXd postgres -c "CREATE DATABASE hermetic_tpl_$n TEMPLATE template0"
        psql -qXd hermetic_tpl_$n -f dumps/tpl_$n.sql >/dev/null
      done
      psql -qXd hermetic_tpl_seed -c "ANALYZE"
    fi
    psql -XAtd postgres -c "select 'private cluster up: fsync=' || current_setting('fsync') || ' synchronous_commit=' || current_setting('synchronous_commit') || ' full_page_writes=' || current_setting('full_page_writes') || ' wal_level=' || current_setting('wal_level')"
    ;;
  stop) as_pg "pg_ctl -D $D -m fast -w stop >/dev/null" ;;
  destroy) as_pg "pg_ctl -D $D -m immediate -w stop >/dev/null" || true; rm -rf $D ;;
esac
