#!/usr/bin/env bash
# Experiment 1 (d): schema load timings; and physical (file-level) identity of clones.
# Run: bin/docker-dev experiments/exact-tests/postgres/exp1b_restore_and_physical.sh
set -euo pipefail
cd "$(dirname "$0")"; . ./env.sh
q() { psql -qXAt -d "${DB:-postgres}" -c "$1"; }
t() { local s=$(date +%s%N); "$@" >/dev/null 2>&1; echo "$(( ($(date +%s%N) - s) / 1000000 ))ms"; }
fresh() { q "DROP DATABASE IF EXISTS hermetic_r" ; q "CREATE DATABASE hermetic_r TEMPLATE template0"; }

if [ -z "${PHYS_ONLY:-}" ]; then
pg_dump -d hermetic_tpl_empty > dumps/tpl_empty.sql
pg_dump -Fc -d hermetic_tpl_empty > dumps/tpl_empty.dump
pg_dump -d hermetic_tpl_seed > dumps/tpl_seed.sql
pg_dump -Fc -d hermetic_tpl_seed > dumps/tpl_seed.dump
ls -l dumps/tpl_* | awk '{print $5, $9}'
for i in 1 2 3; do
  fresh; echo "(d) CREATE DATABASE from template0:            $(t q 'DROP DATABASE hermetic_r' && t q 'CREATE DATABASE hermetic_r TEMPLATE template0')"
  echo "(d) psql -f schema (empty, plain SQL):          $(t psql -qXd hermetic_r -f dumps/tpl_empty.sql)"
  fresh; echo "(d) psql -1 -f schema (single transaction):    $(t psql -qX1d hermetic_r -f dumps/tpl_empty.sql)"
  fresh; echo "(d) pg_restore -j1 (empty, custom format):     $(t pg_restore -d hermetic_r dumps/tpl_empty.dump)"
  fresh; echo "(d) pg_restore -j4 (empty):                    $(t pg_restore -j4 -d hermetic_r dumps/tpl_empty.dump)"
  fresh; echo "(d) psql -f schema+seed rows (plain SQL):      $(t psql -qXd hermetic_r -f dumps/tpl_seed.sql)"
  fresh; echo "(d) pg_restore -j4 (schema+seed rows):         $(t pg_restore -j4 -d hermetic_r dumps/tpl_seed.dump)"
done
q "DROP DATABASE hermetic_r"
fi

echo "== physical identity: md5 of every file under base/<oid> after CHECKPOINT =="
PGDATA=$(q "show data_directory")
sums() { local oid; oid=$(q "select oid from pg_database where datname='$1'"); (cd "$PGDATA/base/$oid" && md5sum * | sort -k2); }
cmp_db() { # $1 label, $2 db
  q "CHECKPOINT"
  local total differ
  total=$(sums hermetic_tpl_seed | wc -l)
  differ=$(diff <(sums hermetic_tpl_seed) <(sums "$2") | grep -c '^>' || true)
  local names; names=$(diff <(sums hermetic_tpl_seed | awk '{print $2}') <(sums "$2" | awk '{print $2}') | grep -c '^[<>]' || true)
  echo "$1: template has $total files; files whose bytes differ (or exist only in the clone): $differ; file names present on one side only: $names"
  diff <(sums hermetic_tpl_seed) <(sums "$2") | grep '^>' | awk '{print $3}' | head -400 > /tmp/differing_files || true
  if [ -s /tmp/differing_files ]; then
    DB=$2 q "select coalesce(string_agg(distinct c.relname, ', '), '(no pg_class match)') from pg_class c where pg_relation_filenode(c.oid)::text in ($(sed "s/_.*//; s/\..*//; s/.*/'&'/" /tmp/differing_files | sort -u | paste -sd,))" | cut -c1-400
  fi
}
for strat in WAL_LOG FILE_COPY; do
  q "DROP DATABASE IF EXISTS hermetic_p"; q "CREATE DATABASE hermetic_p TEMPLATE hermetic_tpl_seed STRATEGY $strat"
  cmp_db "fresh clone ($strat)" hermetic_p
done
psql -qXd hermetic_p -c "BEGIN" -c "INSERT INTO users (name, created_at, updated_at) VALUES ('x', '2026-01-01', '2026-01-01')" -c "ROLLBACK"
cmp_db "FILE_COPY clone after one INSERT + ROLLBACK" hermetic_p
DB=hermetic_p q "select 'users: live rows=' || count(*) || ', heap bytes=' || pg_relation_size('users') from users"
DB=hermetic_p q "VACUUM users"
cmp_db "... then VACUUM users" hermetic_p
q "DROP DATABASE hermetic_p"
