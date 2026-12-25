#!/usr/bin/env bash
# run_real_traces.sh: miss ratios on production traces. Takes about a minute after the download.
# Needs the release build. Deterministic, so there is nothing to repeat.
#
# Writes to bench/results/:
#   real_traces_stats.csv  what the traces look like
#   real_traces_check.txt  C++ and Python agree on the first million requests of each
#   real_traces.csv        misses of S3-FIFO, LRU and Belady's MIN at 0.1%, 1% and 10% of the keys
#   real_traces_why.csv    which requests LRU hits and S3-FIFO misses (tools/lru_only_hits.py)
#   real_traces.png
set -euo pipefail
cd "$(dirname "$0")/.."
hitratio=build/release/hitratio
results=bench/results
traces=third_party/traces
bench/fetch_traces.sh

# -I: the downloaded files are data from outside, and this keeps Python from importing anything that
# lies around next to them.
python3 -I bench/convert_trace.py --header > $results/real_traces_stats.csv
ls $traces/*.zst | xargs -P 6 -I{} sh -c \
    'name=$(basename {} .zst); python3 -I bench/convert_trace.py $name {} '$traces'/$name.bin' |
    sort >> $results/real_traces_stats.csv

ls $traces/*.bin | xargs -P 6 -I{} python3 bench/check_real_traces.py $hitratio {} |
    sort > $results/real_traces_check.txt
cat $results/real_traces_check.txt

echo "trace,policy,capacity,requests,hits,hit_ratio" > $results/real_traces.csv
tail -n +2 $results/real_traces_stats.csv | while IFS=, read -r trace _ unique _; do
    for policy in s3fifo lru min; do
        echo "$trace $policy $((unique / 1000)) $((unique / 100)) $((unique / 10))"
    done
done | xargs -P 6 -L 1 bash -c \
    "$hitratio \$1 $traces/\$0.bin \$2 \$3 \$4 | sed \"s/^/\$0,/\"" |
    sort -t, -k1,2 -k3,3n >> $results/real_traces.csv

python3 tools/lru_only_hits.py --header > $results/real_traces_why.csv
tail -n +2 $results/real_traces_stats.csv | while IFS=, read -r trace _ unique _; do
    for divisor in 1000 100 10; do echo "$trace $((unique / divisor))"; done
done | xargs -P 6 -L 1 bash -c \
    "python3 tools/lru_only_hits.py $hitratio $traces/\$0.bin \$1" |
    sort -t, -k1,1 -k2,2n >> $results/real_traces_why.csv
python3 bench/plot.py
