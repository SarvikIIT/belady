#!/usr/bin/env bash
# run_all.sh: the full benchmark. Writes bench/results/latency.csv and environment.txt.
#
# Usage: bench/run_all.sh            continues where it was stopped, if it was
#        SECONDS_PER_PHASE=3 REPS=5 bench/run_all.sh
#
# Every variant x thread count x pinned or not x workload, REPS times. The order is shuffled, with a
# fixed seed, so that a laptop that heats up or a busy moment doesn't always hit the same variant.
# The "-waits" variants measure the time spent waiting for locks. They are for docs/v1-results.md.
#
# Close other programs first, and leave the machine alone while it runs.
set -euo pipefail
cd "$(dirname "$0")/.."
seconds=${SECONDS_PER_PHASE:-1}
reps=${REPS:-5}
harness=build/release/harness
results=bench/results
csv=$results/latency.csv
cores=$(nproc)

grep -q "BELADY_ROCKSDB_SOURCE_BUILD:BOOL=ON" build/release/CMakeCache.txt || {
    echo "Published numbers need the RocksDB that is built from source:"
    echo "  bench/build_rocksdb.sh"
    echo "  cmake --preset release -DBELADY_ROCKSDB_SOURCE_BUILD=ON && cmake --build --preset release"
    exit 1
}

mkdir -p bench/traces
make_keys() {
    [ -f "bench/traces/$1.bin" ] || python3 bench/gen_trace.py zipf --alpha 0.99 --keys "$2" \
        --length $((1 << 23)) --out "bench/traces/$1.bin"
}
make_keys read_heavy $((1 << 20))
make_keys miss_heavy $((1 << 24))

{
    echo "date: $(date +%F)"
    echo "cpu: $(lscpu | sed -n 's/^Model name: *//p'), nproc $cores"
    echo "kernel: $(uname -r)"
    echo "clock source: $(cat /sys/devices/system/clocksource/clocksource0/current_clocksource)"
    echo "compiler: $(g++ --version | head -1), release preset (-O2 -DNDEBUG)"
    echo "rocksdb: 9.11.2, built from source by bench/build_rocksdb.sh"
    echo "phases: $seconds s untimed, then $seconds s timed, after one warm-up pass over 2^23 keys"
    echo "repetitions: $reps, shuffled with a fixed seed"
} > $results/environment.txt

plan() {
    for rep in $(seq "$reps"); do
        for threads in 1 2 4 8 16 "$cores" $((2 * cores)) $((4 * cores)); do
            for workload in read_heavy miss_heavy; do
                for pin in 0 1; do
                    for variant in lru-mutex s3-mutex s3-spin s3-ticket v2-block v2 rocksdb-lru \
                        rocksdb-hcc; do
                        echo "$variant $workload $threads $pin $rep"
                    done
                done
            done
            for variant in s3-mutex-waits s3-spin-waits s3-ticket-waits; do
                echo "$variant read_heavy $threads 0 $rep"
            done
        done
    done
}

[ -f $csv ] || $harness --header > $csv
total=$(plan | wc -l)
echo "$total runs, about $(((total * (20 * seconds + 15) / 10) / 60)) minutes"
plan | shuf --random-source=<(yes belady) | while read -r variant workload threads pin rep; do
    grep -q "^$variant,$workload,$threads,$pin,$rep," $csv && continue
    $harness --variant "$variant" --workload "$workload" --keys "bench/traces/$workload.bin" \
        --threads "$threads" --pin "$pin" --rep "$rep" --seconds "$seconds" >> $csv
done
echo "done: $(($(wc -l < $csv) - 1)) rows in $csv"
