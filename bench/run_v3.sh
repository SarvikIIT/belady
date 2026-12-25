#!/usr/bin/env bash
# run_v3.sh: version 3 in the harness of bench/run_all.sh, next to version 2 and HyperClockCache.
#
# A separate file, because it was measured on another occasion than latency.csv. So version 2 and
# HyperClockCache run again here, in shuffled order with version 3. Compare only within one file.
#
# Usage: bench/run_v3.sh     about 12 minutes, continues where it was stopped
set -euo pipefail
cd "$(dirname "$0")/.."
harness=build/release/harness
csv=bench/results/v3.csv
[ -f $csv ] || $harness --header > $csv
for rep in 1 2 3 4 5; do
    for threads in 1 8 24 48 96; do
        for workload in read_heavy miss_heavy; do
            for variant in v2-block v2 v3 rocksdb-hcc; do
                echo "$variant $workload $threads $rep"
            done
        done
    done
done | shuf --random-source=<(yes belady) | while read -r variant workload threads rep; do
    grep -q "^$variant,$workload,$threads,0,$rep," $csv && continue
    $harness --variant "$variant" --workload "$workload" --keys "bench/traces/$workload.bin" \
        --threads "$threads" --pin 0 --rep "$rep" --seconds 1 >> $csv
done
echo "done: $(($(wc -l < $csv) - 1)) rows in $csv"
