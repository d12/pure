#!/usr/bin/env bash
# Reruns every experiment (about 8 minutes). From the repo root: bin/docker-dev experiments/exact-tests/postgres/run_all.sh
# Experiment 4b (RSpec) is run from the host instead, see the notes file.
set -euo pipefail
cd "$(dirname "$0")"; R=results
./01_setup_template.sh 2>&1 | grep -v NOTICE | tee $R/setup.txt
bundle exec ruby exp1_reset.rb | tee $R/exp1_main.txt
./exp1b_restore_and_physical.sh 2>&1 | grep -v NOTICE | tee $R/exp1b.txt
./private_cluster.sh start
PGPORT=5544 LABEL=fsync_on bundle exec ruby exp1_reset.rb | tee $R/exp1_fsync_on.txt
bundle exec ruby exp2_violations.rb > $R/exp2.txt 2>&1; tail -30 $R/exp2.txt
bundle exec ruby exp3_harness.rb | tee $R/exp3.txt
PGPORT=5544 bundle exec ruby exp4_probe.rb | tee $R/exp4_probe.txt
./cleanup.sh
