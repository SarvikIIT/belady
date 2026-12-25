"""run_db_bench.py: RocksDB's db_bench with its two block caches and with ours.

Usage: python3 rocksdb/run_db_bench.py [--reps 5] [--only THREADS]
       python3 rocksdb/run_db_bench.py --rounds     how fast the caches learn, about 3 minutes

Fills a database of about 4 GB once, then reads from it at random with every cache and number of
threads, in shuffled order. About 50 minutes. Continues where it was stopped. Writes
bench/results/db_bench.csv.

- Direct reads: otherwise Linux keeps the files in its own cache, and a miss costs almost nothing.
- Nothing is written or compacted, so all runs see the same files. The database isn't opened with
  --readonly: if it has a single level, RocksDB then uses another read path that counts no cache
  hits.
- The hit ratio comes from the counters of one thread, because only those start at 0 in each round.
  The keys are random, so one thread's reads are a fair sample: compared with the totals of all
  threads, they differed by at most 0.3 points.
- Each run first reads the database from start to end, so that every cache starts full. Then it reads
  at random twice. The first round lets the cache find the popular blocks and isn't counted. Without
  the full cache at the start, one thread reads too slowly to fill it, and slow runs would get a
  lower hit ratio.
- "uniform" reads all keys equally often. No eviction policy can do anything clever then. "skewed"
  prefers some keys (db_bench's --read_random_exp_range).
"""
import argparse
import csv
import random
import re
import subprocess
from pathlib import Path

ROOT = Path(__file__).parent.parent
DB_BENCH = ROOT / "build/release/db_bench"
DATABASE = ROOT / "build/db_bench_database"
OUTPUT = ROOT / "bench/results/db_bench.csv"
ROUNDS_OUTPUT = ROOT / "bench/results/db_bench_rounds.csv"
KEYS, VALUE_SIZE = 16_000_000, 400  # fillrandom hits 63% of them, some several times
CACHE_SIZE, BLOCK_SIZE = 512 << 20, 4096
CACHES = {
    "rocksdb-lru": ["--cache_type=lru_cache", f"--cache_size={CACHE_SIZE}"],
    "rocksdb-hcc": ["--cache_type=hyper_clock_cache", f"--cache_size={CACHE_SIZE}"],
    "belady": [f"--cache_uri=belady://capacity={CACHE_SIZE};estimated_entry_charge={BLOCK_SIZE};"
               "print_stats=1"],
}
WORKLOADS = {"uniform": 0, "skewed": 10}
THREADS = [1, 8, 24, 48, 96]
# With the comma: the same name is printed again for every level, as "= 123@level3".
HITS, MISSES = r"\bblock_cache_hit_count = (\d+),", r"\bblock_read_count = (\d+),"
COLUMNS = ["cache", "workload", "threads", "rep", "ops_per_sec", "p50_us", "p99_us", "p999_us",
           "p9999_us", "sample_hits", "sample_misses", "hit_ratio", "found_ratio", "usage_mb",
           "stale_queue_entries", "table_full_evictions", "standalone_inserts", "pinned_skips"]


def db_bench(*arguments):
    command = [DB_BENCH, f"--db={DATABASE}", f"--num={KEYS}", f"--value_size={VALUE_SIZE}",
               f"--block_size={BLOCK_SIZE}", "--compression_type=none", "--bloom_bits=10",
               *arguments]
    done = subprocess.run(command, capture_output=True, text=True)
    if done.returncode != 0:
        raise SystemExit(f"db_bench failed:\n{done.stdout[-2000:]}\n{done.stderr[-2000:]}")
    return done.stdout + done.stderr


def fill():
    if (DATABASE / "filled").exists():
        return
    print("filling the database", flush=True)
    db_bench("--benchmarks=fillrandom,compact", "--disable_wal=1", "--threads=1",
             "--max_background_jobs=8", "--seed=1", "--use_direct_io_for_flush_and_compaction=1")
    (DATABASE / "filled").touch()


def number(pattern, text):
    """The last match: the first round of reads was only the warm-up."""
    return float(re.findall(pattern, text)[-1])


def measure(cache, workload, threads, rep):
    # One thread needs longer until the cache knows the popular blocks.
    seconds = 15 if threads == 1 else 5
    out = db_bench("--benchmarks=readtocache,readrandom,readrandom", "--use_existing_db=1",
                   "--disable_auto_compactions=1", "--use_direct_reads=1", "--histogram=1",
                   "--perf_level=2",  # only counts, no clocks
                   "--readahead_size=4194304",  # only affects readtocache
                   f"--read_random_exp_range={WORKLOADS[workload]}", f"--threads={threads}",
                   f"--duration={seconds}", f"--seed={100 + rep}", *CACHES[cache])
    row = {"cache": cache, "workload": workload, "threads": threads, "rep": rep,
           "ops_per_sec": number(r"readrandom\s*:.*?(\d+) ops/sec", out)}
    for name, percentile in [("p50_us", "P50"), ("p99_us", "P99"), ("p999_us", "P99.9"),
                             ("p9999_us", "P99.99")]:
        row[name] = number(rf"Percentiles:.*?{re.escape(percentile)}: ([\d.]+)", out)
    hits = int(number(HITS, out))
    misses = int(number(MISSES, out))
    row |= {"sample_hits": hits, "sample_misses": misses,
            "hit_ratio": f"{hits / (hits + misses):.4f}"}
    found, total = re.findall(r"\((\d+) of (\d+) found\)", out)[-1]
    row["found_ratio"] = f"{int(found) / int(total):.4f}"
    if cache == "belady":  # these count all rounds
        for name in COLUMNS[-4:]:
            row[name] = int(number(rf"{name}=(\d+)", out))
        row["usage_mb"] = int(number(r" usage=(\d+)", out)) >> 20
    return row


def measure_rounds(rounds=8, seconds=5, threads=24):
    """The hit ratio of skewed reads in one round after the other, starting with a cache that is full
    of blocks from a sequential scan. Shows how many requests a cache needs to learn."""
    with ROUNDS_OUTPUT.open("w", newline="") as file:
        writer = csv.writer(file)
        writer.writerow(["cache", "round", "requests_so_far", "hit_ratio"])
        for cache in CACHES:
            out = db_bench("--benchmarks=readtocache" + ",readrandom" * rounds,
                           "--use_existing_db=1", "--disable_auto_compactions=1",
                           "--use_direct_reads=1", "--perf_level=2", "--readahead_size=4194304",
                           f"--read_random_exp_range={WORKLOADS['skewed']}", f"--threads={threads}",
                           f"--duration={seconds}", "--seed=100", *CACHES[cache])
            requests = 0
            operations = re.findall(r"readrandom\s*:.*?(\d+) operations", out)
            # The first one belongs to readtocache, if it printed one.
            hits, misses = re.findall(HITS, out)[-rounds:], re.findall(MISSES, out)[-rounds:]
            for i, (n, hit, miss) in enumerate(zip(operations, hits, misses, strict=True), start=1):
                requests += int(n)
                ratio = int(hit) / (int(hit) + int(miss))
                writer.writerow([cache, i, requests, f"{ratio:.4f}"])


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--reps", type=int, default=5)
    parser.add_argument("--only", type=int, help="only this number of threads")
    parser.add_argument("--rounds", action="store_true")
    options = parser.parse_args()
    fill()
    if options.rounds:
        measure_rounds()
        return

    done = set()
    if OUTPUT.exists():
        done = {(r["cache"], r["workload"], int(r["threads"]), int(r["rep"]))
                for r in csv.DictReader(OUTPUT.open())}
    plan = [(cache, workload, threads, rep) for rep in range(1, options.reps + 1)
            for threads in THREADS for workload in WORKLOADS for cache in CACHES]
    random.Random("belady").shuffle(plan)
    new_file = not OUTPUT.exists()
    with OUTPUT.open("a", newline="") as file:
        writer = csv.DictWriter(file, COLUMNS)
        if new_file:
            writer.writeheader()
        for run in plan:
            if run in done or (options.only and run[2] != options.only):
                continue
            writer.writerow(measure(*run))
            file.flush()
    print(f"{OUTPUT} is complete")


if __name__ == "__main__":
    main()
