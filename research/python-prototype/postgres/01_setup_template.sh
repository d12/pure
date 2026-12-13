#!/usr/bin/env bash
# Builds the scratch templates from postgres_test (read-only pg_dump source):
#   hermetic_tpl_empty  schema only (what a Crux test database looks like between specs)
#   hermetic_tpl_seed   schema + seed.sql
# Run: bin/docker-dev experiments/exact-tests/postgres/01_setup_template.sh
set -euo pipefail
cd "$(dirname "$0")"; . ./env.sh
mkdir -p results dumps
t() { local s=$(date +%s%N); "$@"; echo "$(( ($(date +%s%N) - s) / 1000000 ))m"; }
psql -qd postgres -c "DROP DATABASE IF EXISTS hermetic_tpl_empty" -c "DROP DATABASE IF EXISTS hermetic_tpl_seed"
echo "pg_dump plain (schema+0 rows): $(t bash -c 'pg_dump -d postgres_test > dumps/schema.sql')s  $(wc -c < dumps/schema.sql) bytes"
echo "pg_dump -Fc:                   $(t bash -c 'pg_dump -Fc -d postgres_test > dumps/schema.dump')s  $(wc -c < dumps/schema.dump) bytes"
psql -qd postgres -c "CREATE DATABASE hermetic_tpl_empty TEMPLATE template0"
echo "psql load of schema.sql:       $(t bash -c 'psql -qXd hermetic_tpl_empty -v ON_ERROR_STOP=1 -f dumps/schema.sql >/dev/null')s"
# postgres_test's sequences are NOT at their initial value (they survive the specs' rollbacks) and pg_dump
# carries that over; record it, then restart every sequence so the template is a clean fixed state.
psql -d hermetic_tpl_empty -Atc "select count(*) filter (where last_value is not null) || ' of ' || count(*) || ' sequences already advanced in the \"empty\" postgres_test; max last_value=' || max(last_value) from pg_sequences"
psql -d hermetic_tpl_empty -Atc "select format('ALTER SEQUENCE %I.%I RESTART;', schemaname, sequencename) from pg_sequences" | psql -qXd hermetic_tpl_empty
psql -qd postgres -c "CREATE DATABASE hermetic_tpl_seed TEMPLATE hermetic_tpl_empty"
echo "seed.sql:                      $(t bash -c 'psql -qXd hermetic_tpl_seed -f seed.sql >/dev/null')s"
psql -d postgres -Atc "select datname, pg_database_size(datname), pg_size_pretty(pg_database_size(datname)) from pg_database where datname like 'hermetic_%' or datname='postgres_test'"
