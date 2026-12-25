# The benchmark harness

Code: `bench/harness.cpp`, `bench/histogram.h`. The sweep: `bench/run_all.sh`.

## What one run does
Threads look keys up in the cache, and insert them after a miss ("read-through"). The keys are drawn from a Zipf distribution (alpha 0.99) and stored in a file beforehand, so the measured loop does no random-number work.

1. **Warm-up:** one pass over all 2^23 keys with 8 threads.
2. **Untimed phase:** throughput and hit ratio.
3. **Timed phase:** the latency of every single request.

Two workloads, both with a cache of 2^18 entries in 16 shards and 64-byte values:

| Workload | Different keys | Typical hit ratio (S3-FIFO / LRU) |
|---|---|---|
| read-heavy | 2^20 | 90% / 88% |
| miss-heavy | 2^24 | 74% / 69% |

## Percentiles, not averages
If 999 requests take 100 ns and one takes 10 ms, the average is 10 µs, which describes none of them. The p99.9 is the time that 999 of 1000 requests stay below. Someone who needs 100 lookups for one answer meets the slowest 1% in most answers, so the tail is what users feel.

**The histogram** has buckets that grow with the value, 64 per power of two. The error is at most 1.6%, whether a request takes 100 ns or 100 ms. Storing every latency instead would need gigabytes and disturb the cache under test.

## The clock costs as much as a hit
Reading `steady_clock` twice takes about 30 ns, and it is included in every latency. The harness measures it and reports it in the column `clock_ns`, but doesn't subtract it. For the same reason, throughput comes from the untimed phase. The CSV has both.

## Coordinated omission
This is a **closed loop**: each thread sends its next request when the last one is done.

Suppose a thread stalls for 10 ms. In reality, requests would keep arriving during those 10 ms, perhaps 10,000 of them, and all would be slow. In a closed loop, the stalled thread sends nothing, so the histogram gets *one* slow request instead of 10,000. The measurement politely waits for the system under test. Gil Tene named this "coordinated omission" ("How NOT to Measure Latency").

So our percentiles say how long a request takes once it has started. They underestimate what users would see at a fixed arrival rate, and more so for the caches with long stalls. The comparison between caches stays fair, or is even too kind to the slow ones.

An open loop would fix it: requests have planned start times, and latency counts from the plan. That would be a natural next step.

## Threads, cores and pinning
The sweep goes from 1 thread to 4 times the number of virtual CPUs (24 here). Beyond 24, the kernel has to take CPUs away from running threads, which is the case that this project is about.

**Pinned** runs bind each thread to one CPU, so that the kernel can't move it.

**On WSL2 that means less than it seems.** Linux runs in a virtual machine here. A thread is pinned to a *virtual* CPU, and Windows decides which real core runs that, and when. The processor has fast and slow cores, but WSL shows 24 identical ones. Windows can also pause a virtual CPU without Linux noticing, so `ru_nivcsw` (how often Linux took the CPU away) misses those pauses.

## Noise
A laptop under WSL2 isn't a quiet machine. Against that:
- 5 repetitions of each configuration, with the median and the min-max range reported
- a shuffled order, so that heat or a background task doesn't always hit the same cache
- one CSV row per run, committed, so every number can be traced

p99.9 is stable enough to compare caches. The maximum is not: one pause by Windows sets it.

## Two traps that this harness fell into, or avoids
- **All threads in one order.** Threads that walk the same key list catch up with each other and then hit freshly cached keys. The fastest cache profits most. Fixed with `KeyWalk`.
- **Counting hits inside the cache.** A shared counter would be one cache line that every core writes on every hit, and would destroy the scalability that is being measured. Each thread counts for itself.
