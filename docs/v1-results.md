# Version 1: where the tail comes from

Version 1 is the classic design: the cache is split into 16 shards, and each has one lock. Every request takes it, also a hit.

![p99.9](../bench/results/latency.png)

All numbers here: read-heavy workload, threads not pinned, 24 virtual CPUs, medians of 5 runs, from [latency.csv](../bench/results/latency.csv). p99.9 in µs:

| Threads | LRU, mutex | S3-FIFO, mutex | spin lock | ticket lock |
|---|---|---|---|---|
| 1 | 1.4 | 1.8 | 2.2 | 2.6 |
| 8 | 75 | 63 | 12 | 11 |
| 16 | 117 | 133 | 23 | 27 |
| 24 | 141 | 160 | 47 | 463 |
| 48 | 340 | 291 | 78 | 213,910 |
| 96 | 414 | 430 | 16,122 | 729,809 |

## 1. It is the lock

The variants ending in `-waits` measure how long each request waits for its lock (`bench/timed_lock.h`). For the slowest 0.1% of the requests:

| Threads | mutex: share of the time spent waiting | spin | ticket |
|---|---|---|---|
| 1 | 5% | 3% | 5% |
| 4 | 80% | 66% | 65% |
| 24 | 88% | 96% | 100% |
| 96 | 97% | 99% | 100% |

So the tail isn't the hash table, the eviction or the memory allocator. It is waiting.

LRU and S3-FIFO behind the same mutex have about the same tail. **A better policy alone doesn't help.** What S3-FIFO offers is that its hits *could* do without the lock. That is version 2.

## 2. Below 24 threads: sleeping, not preemption

The usual explanation is that the OS takes the CPU away from the thread that holds the lock. **With fewer threads than CPUs, the measurements don't support that:**

| Mutex, threads | locks held for more than 100 µs | involuntary context switches |
|---|---|---|
| 8 | 0 | 4 |
| 16 | 2 | 12 |
| 24 | 2 | 31 (but see below) |
| 48 | 315 | 119,339 |
| 96 | 635 | 190,895 |

(per run, with about one second of measuring)

24 threads are the border: these runs had 31 involuntary switches, the ones without the time measurement 2,236. With 16 threads and fewer, both kinds had 12 or fewer.

Up to 16 threads there are enough CPUs for everybody, and holders are almost never interrupted. But the p99.9 is already 63 to 133 µs. The spin lock protects the same code, and is 5 to 6 times lower there. The difference between the two locks: a thread that waits for a mutex **goes to sleep**, and must be **woken up** by the kernel. So that is the likely cause. We didn't trace the wakeups directly: `perf` isn't available in this WSL installation.

## 3. More threads than CPUs: now it is preemption

From 24 to 48 threads, long holds jump from 2 to 315, and involuntary switches to over 100,000. Now lock holders do lose their CPU in the middle:

```
thread A  | takes the lock |-- descheduled ---------------------| runs, unlocks |
thread B  |      wants the lock, waits ..................................| gets it
thread C  |            wants the lock, waits .....................................| gets it
```

What each lock makes of that:

- **Mutex: slow, but steady.** Waiting threads sleep, so the CPUs are free for whoever holds a lock. 430 µs with 96 threads.
- **Spin lock: collapses.** Waiting threads use up their whole time slice, on CPUs that the holder needs. 16 ms with 96 threads, and throughput falls from 12.4 (24 threads) to 2.0 million requests per second.
- **Ticket lock: collapses hardest.** The lock can only go to the next number. If that thread isn't running, nobody can take the lock, although it is free. 0.7 *seconds* with 96 threads, and 0.03 million requests per second. Note its "long holds": only 1. The holders are fine. It is the *next in line* who is missing.

The ticket lock's collapse already begins at 24 threads, where every CPU is needed for some other thread now and then. The runs differ a lot there: compare the ranges in [tables.md](../bench/results/tables.md).

## 4. What follows for version 2

Making the critical section shorter or choosing another lock only moves the problem. **Readers must not wait for anyone.** So: no lock for a hit, and no waiting for an insert.

## How sure are we?

- **The hit ratios match**, so the variants do the same work. lru-mutex and RocksDB's LRUCache differ by at most 0.25 points, s3-mutex and s3-spin by 0.47.
- **One exception:** s3-ticket is up to 1.6 points higher than s3-mutex, with 48 and 96 threads. It answers so few requests there (0.03 million per second) that its hit ratio comes from a small sample. Its latency doesn't depend on that.
- **Pinning changes little** below 24 threads. WSL pins threads to *virtual* CPUs.
- **The histograms are a closed loop:** a thread that waits sends nothing. With a fixed arrival rate, all these tails would be longer.
