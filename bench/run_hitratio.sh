#!/usr/bin/env bash
# run_hitratio.sh: every hit-ratio measurement. Takes about a minute. Needs the release build.
#
# There is nothing to repeat or average: the traces are seeded and the caches are deterministic,
# so running this again gives the same files.
#
# Writes to bench/results/:
#   hitratio.csv          S3-FIFO, LRU and Belady's MIN at 0.1% to 10% of the key space
#   harness_defaults.csv  the hit ratios of the two workloads that the latency harness uses
#   paper_variants.csv    what the paper's text and its pseudocode disagree about
#   hitratio.png
set -euo pipefail
cd "$(dirname "$0")/.."
hitratio=build/release/hitratio
traces=bench/traces
results=bench/results
mkdir -p $traces

# ---- Traces ----
make_trace() { [ -f "$traces/$1.txt" ] || python3 bench/gen_trace.py "${@:2}" --out "$traces/$1.txt"; }
for alpha in 0.6 0.8 0.99 1.2; do
    make_trace zipf_$alpha zipf --alpha $alpha --keys 100000 --length 1000000 &
done
make_trace scanmix_0.99 scanmix --alpha 0.99 --keys 100000 --length 1000000 &
make_trace read_heavy zipf --alpha 0.99 --keys $((1 << 20)) --length $((1 << 23)) &
make_trace miss_heavy zipf --alpha 0.99 --keys $((1 << 24)) --length $((1 << 23)) &
wait
sweep="zipf_0.6 zipf_0.8 zipf_0.99 zipf_1.2 scanmix_0.99"

# ---- Measurements: one process per trace and policy, at most 8 at a time ----
# $1 = output file, $2 = capacities, $3 = extra option; reads "trace policy" lines
measure() {
    echo "trace,policy,capacity,requests,hits,hit_ratio" > "$1"
    xargs -P 8 -L 1 bash -c \
        "$hitratio $3 \$1 $traces/\$0.txt $2 | sed \"s/^/\$0,/\"" | sort -t, -k1,2 -k3,3n >> "$1"
}
for trace in $sweep; do for policy in s3fifo lru min; do echo $trace $policy; done; done |
    measure $results/hitratio.csv "100 200 500 1000 2000 5000 10000" ""
# As in the harness: 2^18 entries, and one uncounted pass over the keys to warm up.
for trace in read_heavy miss_heavy; do for policy in s3fifo lru; do echo $trace $policy; done; done |
    measure $results/harness_defaults.csv $((1 << 18)) --warm
python3 tools/paper_variants.py $(printf "$traces/%s.txt " $sweep) > $results/paper_variants.csv

python3 bench/plot.py
