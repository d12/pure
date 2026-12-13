#!/usr/bin/env bash
# Drops every hermetic_* scratch database, the private cluster and the regenerable dumps.
# Run: bin/docker-dev experiments/exact-tests/postgres/cleanup.sh
set -uo pipefail
cd "$(dirname "$0")"; . ./env.sh
./private_cluster.sh destroy 2>/dev/null
for d in $(psql -XAtd postgres -c "select datname from pg_database where datname like 'hermetic\_%'"); do psql -qXd postgres -c "DROP DATABASE \"$d\" WITH (FORCE)"; done
rm -rf dumps/*
psql -XAtd postgres -c "select 'remaining databases: ' || string_agg(datname, ', ' order by datname) from pg_database"
