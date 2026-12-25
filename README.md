# belady

A concurrent in-memory cache in C++20 whose reads never take a lock, built to keep the slowest requests fast.

Caches sit on the hot path of almost every system. The usual design is a hash map plus an LRU list behind a mutex, often split into shards. Every hit then takes a lock and moves a node. When the OS takes the CPU away from a thread that holds the lock, every other thread that needs this shard has to wait. That wait shows up in the p99.9: the latency that 1 request in 1000 exceeds.

`belady` uses the S3-FIFO eviction policy (Yang et al., SOSP 2023), where a hit only raises a small counter and moves nothing. That makes a lock-free read path possible: readers copy an entry and use a sequence number to check that nobody changed it meanwhile (a seqlock). Inserts don't wait either. If the shard is busy, the insert is skipped, which a cache is allowed to do.

![p99.9 latency against the number of threads](bench/results/latency.png)

*Named after László Bélády, whose 1966 MIN algorithm (evict what is needed furthest in the future) is the optimum that every eviction policy tries to approach.*

## Results

Read-heavy workload (about 90% hits), threads not pinned, 24 virtual CPUs. Medians of 5 runs. All configurations with their ranges: [tables.md](bench/results/tables.md).

| | 24 threads: Mops/s | p99.9 µs | p99.99 µs | 96 threads: Mops/s | p99.9 µs | p99.99 µs | hit ratio |
|---|---|---|---|---|---|---|---|
| LRU, mutex | 4.7 | 141 | 274 | 7.4 | 414 | 786 | 87.6% |
| S3-FIFO, mutex | 3.7 | 160 | 274 | 7.4 | 430 | 655 | 89.9% |
| S3-FIFO, spin lock | 12.4 | 47 | 2,720 | 2.0 | 16,122 | 56,099 | 89.6% |
| S3-FIFO, ticket lock | 4.9 | 463 | 3,998 | 0.03 | 729,809 | 931,135 | 89.8% |
| RocksDB LRUCache | 5.8 | 129 | 283 | 10.1 | 504 | 1,475 | 87.6% |
| RocksDB HyperClockCache | 76.8 | 2.5 | 26 | 67.5 | 2.7 | 133 | 87.7% |
| **belady v2-block** (inserts wait) | 21.4 | 92 | 195 | 26.9 | 479 | 991 | 89.6% |
| **belady v2** (inserts skip) | 103.9 | 3.2 | 30 | 149.9 | 3.6 | 30 | 89.9% |

Compared with the alternatives:

- Compared with the same policy behind a mutex, p99.9 is 50 times lower with 24 threads (3.2 instead of 160 µs) and 120 times lower with 96 (3.6 instead of 430 µs). It hardly changes with the number of threads.
- Compared with RocksDB's HyperClockCache, which is also lock-free, p99.9 is a tie (3.2 and 2.5 µs with 24 threads, 3.6 and 2.7 µs with 96). belady has more throughput (1.4 times with 24 threads, 2.2 times with 96), and with more threads than CPUs a lower p99.99.
- That lead has a price: belady skips the insert when a shard is busy. With 24 threads that happens for 51% of the misses, with 96 for 89%. HyperClockCache inserts them all, and allocates memory for each value.
- Without skipping (`v2-block`), hits stay fast, but misses wait for the lock. p99.9 over all requests is then no better than with a mutex under heavy load (479 µs with 96 threads). Over hits alone it is 9.9 instead of 422 µs.
- The hit ratio doesn't suffer from skipping here (at most 0.8 points away from the mutex version, in either direction), but the popular keys never change in this workload.
- Spin locks beat the mutex up to 24 threads, and collapse beyond. The fair ticket lock collapses hardest: 0.03 million requests per second. Why: [docs/v1-results.md](docs/v1-results.md).

![Throughput](bench/results/throughput.png)

Machine: Intel i7-13700HX laptop, WSL2 with 24 virtual CPUs, GCC 15.2, RocksDB 9.11.2 built from source ([environment.txt](bench/results/environment.txt)). Cache: 2^18 entries of 64 bytes, 16 shards. Keys: Zipf 0.99 over 2^20 keys (read-heavy) or 2^24 keys (miss-heavy).

## Inside RocksDB

Version 3 of belady returns handles, as a database needs them, and plugs into RocksDB as its block cache. RocksDB's own benchmark, `db_bench`, reads at random from a database of 4 GB on disk, with a block cache of 512 MB. "Skewed" reads prefer some keys. Medians of 5 runs:

| Skewed reads | 24 threads: reads/s | p99.9 ms | hit ratio | 96 threads: reads/s | p99.9 ms | hit ratio |
|---|---|---|---|---|---|---|
| RocksDB LRUCache | 299,000 | 0.57 | 49.0% | 571,000 | 2.3 | 48.8% |
| RocksDB HyperClockCache | 308,000 | 0.56 | 48.8% | 572,000 | 2.0 | 48.7% |
| **belady v3** | 307,000 | 0.57 | **53.9%** | 632,000 | 2.7 | **55.4%** |

![db_bench: throughput, hit ratio, and how fast the caches learn](bench/results/db_bench.png)

- The hit ratio is 5 to 7 points higher with 24 threads or more, in every single run.
- The throughput is mostly a tie. The median is 10% higher with 96 threads, but the runs spread widely, and the ranges overlap. The disk decides here, and its speed varies.
- The tail isn't better. With 96 threads, belady's p99.9 has the highest median of the three (2.7 against 2.0 and 2.3 ms).
- belady needs longer to learn. After a scan through the whole database, its hit ratio needs about 6 million requests to settle at 56%, the others about 4 million to settle at 49%. With one thread there were too few requests, and belady was 1 point *behind*.
- With uniform reads, all three are equal within the noise. No policy can help there. belady's hit ratio is 0.3 points lower.
- Lock-free or not hardly matters here. Even LRUCache, which locks on every hit, keeps up, because the disk takes far longer than any lock.

Without a disk, version 3 clearly loses to HyperClockCache. In belady's own harness, where a miss costs almost nothing, inserts queue up at the shard's lock:

| Read-heavy, 24 threads | Mops/s | p99.9 µs | p99.9 µs, hits only | inserts skipped |
|---|---|---|---|---|
| RocksDB HyperClockCache | 70.0 | 2.7 | 1.2 | 0% |
| belady v2 | 107.5 | 3.2 | 0.9 | 50% |
| belady v3 | 22.4 | 82 | 0.8 | 0% |

All numbers with their ranges: [v3_tables.md](bench/results/v3_tables.md).

## How it works

```
                          key --mix bits--> highest bits: shard      lowest bits: home slot
                                                 |
        +----------------------------------------+----------------------------------------+
        | one shard                                                                       |
        |                                                                                 |
        |   get (no lock)                              put (mutex, or skip if it is busy) |
        |     |                                          |                                |
        |     v                                          v                                |
        |   slot table, preallocated                   queues of keys                     |
        |   +-----+----------+-----+------+-------+    +--------------------------------+ |
        |   | seq | occupied | key | freq | value |    | S  small, 10%: new keys        | |
        |   +-----+----------+-----+------+-------+    | M  main, 90%: proven keys      | |
        |   | seq | occupied | key | freq | value |    | G  ghost: keys that S dropped  | |
        |   +-----+----------+-----+------+-------+    +--------------------------------+ |
        +---------------------------------------------------------------------------------+
```

A read loads the slot's sequence number, copies the value and checks the number again. If it changed, the read retries, and after 64 tries it reports a miss. The only thing readers ever write is the counter `freq`, and they stop once it reaches 3. A write makes the sequence number odd, changes the slot and makes it even again.

Slots are allocated once and never freed, so a reader can't touch freed memory. Deleting an entry moves the later ones forward to close the gap (linear probing without tombstones). A reader may miss an entry while it is being moved, but it never gets a wrong one.

Version 3, for large values, returns handles instead of copies. Each slot has one atomic word with a reference count, the hit counter and a state. A lookup raises the count, checks the key again, and returns a pointer that stays valid until it is released. Its capacity is in bytes. Lookups and releases take no lock, inserts do. It follows the design of RocksDB's HyperClockCache, with S3-FIFO as the policy: [docs/05-handles.md](docs/05-handles.md).

There is also a version 1, `Sharded<Policy, Lock>`: the classic design with one lock per shard, for LRU or S3-FIFO and for a mutex, a spin lock or a ticket lock. It is the baseline, and it shows where the tail comes from: [docs/v1-results.md](docs/v1-results.md).

## Hit ratio

![Hit ratio of S3-FIFO, LRU and the offline optimum](bench/results/hitratio.png)

S3-FIFO had a higher hit ratio than LRU at all 35 points measured, by 1.1 to 12.2 percentage points ([hitratio.csv](bench/results/hitratio.csv)). These are synthetic traces: Zipf distributions, and one with sequential scans.

### On production traces

The first 4 to 5 million requests of six public traces. The best policy is in bold; the optimum knows the future.

| Miss ratio in %: S3-FIFO / LRU / optimum | cache 0.1% of the keys | 1% | 10% |
|---|---|---|---|
| Twitter cluster 52 | **40.6** / 41.0 / 29.7 | **25.3** / 27.1 / 18.0 | **14.9** / 15.4 / 11.0 |
| Twitter cluster 45 | **52.3** / 53.5 / 45.3 | **44.4** / 46.8 / 38.5 | **38.8** / 39.5 / 35.6 |
| Meta key-value | **40.3** / 42.5 / 34.9 | **34.0** / 35.4 / 25.3 | **20.6** / 22.0 / 15.3 |
| Meta CDN | 65.8 / **64.6** / 58.3 | **59.9** / 60.6 / 53.0 | **54.1** / 55.0 / 49.7 |
| Wikipedia CDN | **88.9** / 93.9 / 80.0 | **75.1** / 82.8 / 62.3 | **51.8** / 58.2 / 40.3 |
| Meta block storage | 53.9 / **52.3** / 46.7 | 51.2 / **47.5** / 45.0 | 46.5 / **45.4** / 45.0 |

![Miss ratios on production traces](bench/results/real_traces.png)

- S3-FIFO wins at 14 of 18 points, by up to 7.7 percentage points (Wikipedia, 1%).
- LRU wins on the storage trace, at all three sizes, by up to 3.6 points, and on the CDN trace with the smallest cache.
- Why: many blocks there are requested a second time, but only after S3-FIFO's small queue has dropped them. With the 1% cache, 87% of the hits that only LRU gets are second requests ([real_traces_why.csv](bench/results/real_traces_why.csv)). The S3-FIFO paper describes this pattern as its weak spot (section 5.2).

Every object counts as one entry, whatever its size. The traces come from the [libCacheSim collection](https://github.com/cacheMon/cache_dataset). Their original publishers are named in [bench/fetch_traces.sh](bench/fetch_traces.sh). `bench/run_real_traces.sh` downloads 240 MB and repeats all of this.

## How it is tested

- The policy, request by request. `tools/ref_s3fifo.py` is the paper's pseudocode, line by line. The C++ versions must give the same hit or miss for every request of 7 traces at 14 capacities. The same holds for the first million requests of each production trace.
- Concurrency. Threads hammer tiny caches, so that slots are reused constantly. Every value says which key it belongs to, and every hit is checked, in the benchmark too. All tests also run under ThreadSanitizer, AddressSanitizer and UBSan.
- The memory orders, with a model checker. Stress tests can't find a missing fence on x86, and ThreadSanitizer ignores fences: with both of ours deleted, every test still passed. So the protocol is modelled for herd7, which shows that a torn read is impossible with the fences and possible without either one. The reference counts of version 3 are modelled the same way ([tests/litmus](tests/litmus)).
- RocksDB's own tests. Version 3 also works as RocksDB's block cache ([rocksdb/](rocksdb)). Of the 26 tests that RocksDB runs on its caches, 22 pass. The other four test things that don't apply here, for example that a popular key is evicted by many one-time keys. One by one: [docs/decisions.md](docs/decisions.md).
- The tests themselves. Bugs were planted in the policy, in the lock-free table and in the reference counts to see whether the tests notice.

## Build and run

Needs CMake 3.25, Ninja, a C++20 compiler and Python 3 with numpy. Optional: RocksDB for the comparison, herd7 for the litmus tests, matplotlib and pandas for the plots.

```
sudo apt install cmake ninja-build g++ python3-numpy python3-matplotlib python3-pandas librocksdb-dev herdtools7

cmake --preset release && cmake --build --preset release && ctest --preset release
```

The presets `debug` (AddressSanitizer, UBSan) and `tsan` (ThreadSanitizer) work the same way.

```cpp
#include "v2_cache.h"

belady::V2Cache cache(/*capacity=*/1 << 18, /*value_size=*/64, /*shards=*/16, /*drop_when_busy=*/true);
if (!cache.get(key, value)) {   // value: a std::span<std::byte> of 64 bytes
    load(key, value);
    cache.put(key, value);
}
```

To repeat the measurements:

```
bench/run_hitratio.sh         # hit ratios, under a minute
bench/run_real_traces.sh      # the production traces, downloads 240 MB
bench/build_rocksdb.sh        # RocksDB without debug assertions
cmake --preset release -DBELADY_ROCKSDB_SOURCE_BUILD=ON && cmake --build --preset release
bench/run_all.sh              # latency and throughput, about 80 minutes
bench/run_v3.sh               # version 3 in the same harness, about 10 minutes
python3 rocksdb/run_db_bench.py            # inside RocksDB, about 50 minutes, needs libgflags-dev
python3 rocksdb/run_db_bench.py --rounds   # how fast the caches learn, about 3 minutes
python3 bench/plot.py
```

## Limitations

- Versions 1 and 2 hold small, fixed-size values. Every hit copies the value, and the capacity is a number of entries.
- Version 3 writes to shared memory twice per hit (reference count up and down), and its inserts wait for the shard's lock. If misses are cheap, HyperClockCache is the better choice.
- `db_bench` was run with 4 GB of data on one laptop SSD, behind WSL2's virtual disk. Direct reads bypass Linux's page cache. Whether Windows keeps parts of the file in memory can't be ruled out. The runs vary by up to almost a factor of 4.
- Memory. A slot for a 64-byte value takes 128 bytes, and at least half of the slots are empty.
- Skipped inserts cost nothing in this benchmark, where the popularity of keys never changes. A workload whose popular keys change suddenly would adapt more slowly. That isn't measured.
- The machine. All numbers come from a laptop under WSL2. Pinning a thread there means pinning it to a *virtual* CPU. Windows still decides which real core runs it, and can pause it unnoticed.
- Closed-loop benchmark. A thread that stalls sends no requests meanwhile, so the real tail under a fixed arrival rate would be longer ("coordinated omission", [docs/04-harness.md](docs/04-harness.md)).
- The fences are shown to be right in a model of the protocol, not in the C++ code itself.

A note on trading systems: they pin hot threads to isolated cores, so lock holders are rarely descheduled, and this exact problem is rare there. What carries over is the method: judging by p99.9 and not by averages, readers that never block, seqlocks (common for market-data snapshots), memory ordering, and keeping cache lines unshared.

Possible next steps: lock-free inserts, a small queue whose size adapts, and an open-loop benchmark.

## Documentation

| | |
|---|---|
| [01-theory](docs/01-theory.md) | eviction, lock-holder preemption, the C++ memory model |
| [02-seqlock](docs/02-seqlock.md) | the read protocol, and how it was checked |
| [03-v2](docs/03-v2.md) | the lock-free table and cache |
| [04-harness](docs/04-harness.md) | how the latencies are measured |
| [05-handles](docs/05-handles.md) | version 3: reference counts, and how erased entries are freed |
| [v1-results](docs/v1-results.md) | where the tail of the locked versions comes from |
| [atomics](docs/atomics.md) | every atomic operation, its memory order, and why |
| [v3 tables](bench/results/v3_tables.md) | version 3 in the harness and inside RocksDB, all numbers |
| [decisions](docs/decisions.md) | alternatives considered, and what each choice costs |

## References

- J. Yang, Y. Zhang, Z. Qiu, Y. Yue, R. Vinayak: *FIFO queues are all you need for cache eviction*, SOSP 2023
- H.-J. Boehm: *Can Seqlocks Get Along With Programming Language Memory Models?*, MSPC 2012
- L. A. Belady: *A study of replacement algorithms for a virtual-storage computer*, IBM Systems Journal, 1966
- R. and A. Arpaci-Dusseau: *Operating Systems: Three Easy Pieces*, chapter 28
- RocksDB: `cache/lru_cache.cc` and `cache/clock_cache.h`
- G. Tene: *How NOT to Measure Latency*
