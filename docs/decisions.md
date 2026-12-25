# Decisions

Every non-obvious choice, as Decision / Alternatives / Why / Cost.

## Policy

### Where the paper's text and its pseudocode disagree, follow the pseudocode
- **What differs:** the text clears an entry's freq when it moves from S to M, and removes a key from G when it is requested again. Algorithm 1 does neither. libCacheSim does what the text says. (`docs/refs/s3fifo.md` has the quotes.)
- **Why:** one fixed source of truth lets the C++ be compared request by request. It is also simpler: G stays a plain FIFO, and nothing is ever removed from its middle.
- **Cost:** none that matters. The hit ratio differs by less than 0.1 percentage points in all 15 configurations measured (`bench/results/paper_variants.csv`, made by `tools/paper_variants.py`).

### The move-to-main threshold is `freq > 1`, and G holds `9 * C / 10` keys
- **Alternatives:** none needed. The text, the pseudocode and libCacheSim agree on both.
- **Why rounded down:** it needs one exact rule that C++ and Python share. A cache of 1 entry then has a ghost queue of 0, so it remembers nothing.

### "S has reached 10%" is `10 * |S| >= C`, and "M is full" is `10 * |M| >= 9 * C`
- **Alternatives:** compute both limits once, as rounded numbers.
- **Why:** integer arithmetic has nothing to round, so there are no special cases for tiny caches, and C++ and Python can't differ. Capacities 1 to 12 are tested.
- **Cost:** two multiplications per eviction.

### The rings for S and M can each hold the whole cache
- **Alternatives:** 10% and 90%, as the design suggests.
- **Why:** nothing is evicted until the cache is full, so S holds everything while it fills up for the first time. In tiny caches M can too.
- **Cost:** 8 bytes per entry more than strictly needed.

### One insert can evict two entries
- **What happens:** when a promotion fills M, `evictM` evicts one key, and then the loop in `evictS` goes on until it has evicted one from S. The cache is then one entry below its capacity.
- **Why keep it:** it is what Algorithm 1 says. The next insert fills the gap.

### evictM reinserts at most `3 * |M|` keys
- **Alternatives:** no limit, as in the paper.
- **Why:** in the concurrent cache (v2), readers can raise freq while the writer scans and holds the lock. Without a limit, the scan has no guaranteed end.
- **Cost:** none with one thread. Each freq is at most 3, so the limit can't be reached. The exact-sequence test checks that it never is.

### G stores the keys themselves
- **Alternatives:** 4-byte hashes, as the paper suggests.
- **Why:** our keys are only 8 bytes, and hash collisions would make the C++ differ from the reference.
- **Cost:** 4 more bytes per ghost.

### Overwriting a key counts as a use in LRU, but not in S3-FIFO
- **Why:** S3-FIFO: an overwrite changes neither queue nor freq. LRU: a write is a use in the textbook design, so the entry moves to the front.
- **Cost:** none in the benchmarks. There a key is only written after a miss.

### Belady's MIN also inserts every key it misses on
- **Alternatives:** let it skip keys that are not worth caching. That gives a slightly higher bound.
- **Why:** all our policies insert on every miss, so this is the best that a policy of the same kind could do.

## Data model

### Capacity is a number of entries, and all values have the same size
- **Alternatives:** charge each entry by its bytes, as RocksDB does.
- **Why:** the concurrent cache can then allocate all its memory up front.
- **Cost:** unsuitable for values of mixed sizes.

### `get` copies the value out
- **Alternatives:** return a reference-counted handle to the entry.
- **Why:** the entry can be evicted at any time after `get` returns. A copy can't dangle.
- **Cost:** copying gets expensive for large values.

## Sharded cache

### 16 shards by default, chosen by the highest bits of a mixed hash
- **Alternatives:** the lowest bits, or the key itself.
- **Why:** the table of the concurrent cache uses the lowest bits. With the same bits, all keys of a shard would crowd into one part of its table. The mixer is splitmix64's finalizer: a few instructions, and different keys never collide.
- **Cost:** a very hot shard stays hot. More shards don't help against one very popular key.

### The capacity is split evenly, and a remainder goes to the first shards
- **Why:** the total then stays exactly what was asked for.
- **Cost:** a shard can evict while another one still has room.

### One virtual interface for all variants
- **Alternatives:** templates, so that the compiler can inline each cache into the benchmark.
- **Why:** one harness and one set of tests drive everything, RocksDB included.
- **Cost:** a virtual call of a few nanoseconds per operation, the same for every variant.

### The spin lock backs off up to 64 pauses, and the ticket lock doesn't back off
- **Why:** backoff stops waiting threads from rushing in all at once. In a ticket lock only one thread can go next, so there is no rush to prevent.

## Benchmark harness

### Threads walk the key array in blocks, each in its own scattered order
- **Alternatives:** the same order for all, with different starting points.
- **Why:** with one common order, faster threads catch up with slower ones and find their keys freshly cached, which raises the hit ratio of fast caches. See the bug log.
- **Cost:** some blocks come up again sooner than in a single pass over the array. That raises every variant's hit ratio by 1 to 2 points compared with `harness_defaults.csv`, equally for all.

### The warm-up always uses 8 threads, whatever the measured number is
- **Alternatives:** warm up with the threads under test.
- **Why:** each variant should start with an equally full cache. And 96 threads on a ticket lock would need minutes for the warm-up alone.

### Throughput and latency come from two separate phases
- **Why:** reading the clock twice costs about 30 ns, similar to a cache hit. Both throughputs are in the CSV, so the effect is visible.

### Closed loop
- **Alternatives:** send requests at a fixed rate and measure from the time each one was due.
- **Why:** simpler, and enough to compare caches with each other.
- **Cost:** coordinated omission. While a thread is stuck, it sends nothing, so one long stall counts as one slow request. The real effect on users would be larger than our tail shows. Upgrade path: stretch goal S4 of the plan.

### RocksDB settings
| Setting | Value | Why |
|---|---|---|
| `metadata_charge_policy` | `kDontChargeCacheMetadata` | By default, bookkeeping counts as well. A cache for 10,000 entries of 64 bytes then holds 4,210. |
| key length | 16 bytes: the key, then 8 zeros | HyperClockCache accepts nothing else |
| `high_pri_pool_ratio` | 0 (LRU only) | one plain LRU list instead of two |
| `estimated_entry_charge` | the value size (HyperClockCache only) | the exact size of every entry, so its table has the right size |
| `num_shard_bits` | the same number of shards as ours | |
| `strict_capacity_limit` | false (the default) | |

### Published numbers use RocksDB 9.11.2 built from source
- **Alternatives:** Ubuntu's package of the same version.
- **Why:** the package is compiled with debug assertions on, which would make RocksDB look slower than it is. `bench/build_rocksdb.sh` builds it with `-O3 -DNDEBUG` for any x86-64 CPU. Our own code uses `-O2 -DNDEBUG`, also for any x86-64 CPU.

### Phases of 1 second, not 3
- **Alternatives:** 3 seconds.
- **Why:** in a pilot with 5 repetitions, 1 s and 3 s gave the same spread between runs. Five short runs spread over the whole session show more than fewer long ones, and the sweep takes 80 minutes instead of 3 hours.
- **Cost:** the ticket lock answers only about 30,000 requests per second with 48 and 96 threads. Its hit ratio there is up to 1.6 points off, which is more than the 1 point that the plan allows. The latencies still show the collapse clearly.

### The causes of the tail are measured inside the program
- **Alternatives:** `perf sched` and `perf lock`.
- **Why:** `perf` isn't installed for this WSL kernel. Instead, a lock wrapper measures waiting and holding times, and the kernel's counter of involuntary context switches is read per run.
- **Cost:** we see *that* a thread waited, but not the wakeup itself. `docs/v1-results.md` says so where it matters.

## Version 2: reads without a lock

### S3-FIFO, not LRU, CLOCK or SIEVE
- **LRU:** every hit moves a list node, so every hit needs the lock. That is the problem to be solved.
- **CLOCK:** a hit only sets a bit, so it would work too. RocksDB's HyperClockCache is a variant of it. But new keys get a full round before they can be evicted, so one-hit wonders take up space.
- **SIEVE:** simpler than S3-FIFO, with one queue, and hits only set a bit. But it removes entries from the middle of the queue, which a ring can't do, and it isn't resistant to scans.
- **Why S3-FIFO:** hits move nothing, its queues are plain FIFO rings, and it filters one-hit wonders.
- **Cost:** three queues, and more rules to get right.

### A seqlock per slot
| Alternative | Why not |
|---|---|
| Reference-counted handles (HyperClockCache) | Every hit then writes to the entry twice, to count up and down, and all cores fight over a popular one. In return, values aren't copied, so it is better for large ones. |
| Hazard pointers | Each read has to announce its pointer and issue a full fence. They solve safe freeing, and here nothing is ever freed. |
| Epochs | Cheap for readers, but one descheduled reader stops all freeing. |
| Reader-writer lock | Readers still write to the lock, so its cache line travels between the cores. |

- **Cost:** a hit copies the value, so this suits small values.

### Only fixed-size values, stored inside the slot
- **Alternatives:** a pointer to the value.
- **Why:** a reader would have to follow the pointer before it can know whether the slot is still valid.
- **Cost:** no mixed sizes.

### Linear probing with backward-shift deletion
- **Alternatives:** tombstones, or chaining with linked lists.
- **Why:** every insert into a full cache deletes something, so tombstones would pile up, and the table would need rebuilding while readers use it. Chains need pointers, and then the question is again when to free a node. Linear probing also reads neighbouring memory.
- **Cost:** a deletion may move several entries, and readers can miss an entry that is being moved.

### The table is at most half full
- **Alternatives:** 70% to 90%, as in many hash tables.
- **Why:** linear probing gets slow quickly as the table fills up. At one half, a search for a missing key looks at 2.5 slots on average (Knuth). Short clusters also mean that a deletion moves few entries.
- **Cost:** memory, twice the slots.

### False misses are allowed
- **Why:** a cache may forget. The caller handles a miss anyway. In return, readers need no protection against moving entries.
- **Cost:** too small to see in the hit ratios.

### Lost updates of `freq` are allowed
- **Alternatives:** `fetch_add`.
- **Why:** `freq` only has to say "popular or not". An atomic increment costs much more than a load and a store, and couldn't stop at 3.
- **Cost:** now and then an entry is evicted slightly too early.

### `freq` isn't written when it is already 3
- **Why:** each write takes the cache line away from all other cores. Popular entries reach 3 almost at once, and from then on all cores can share the line.
- **Cost:** none, the value would be the same.

### Inserts are skipped when the shard is busy (`drop_when_busy`)
- **Alternatives:** wait for the lock (`v2-block`, also benchmarked), or lock-free inserts (not built).
- **Why:** then no request ever waits for a lock. A popular key misses again soon and gets another chance.
- **Cost:** many inserts are skipped under load (see the README). With a fixed popularity, as in our benchmark, the hit ratio doesn't suffer. A workload whose popular keys change suddenly would adapt more slowly. We don't measure that.

### The caller counts skipped inserts, not the cache
- **Why:** the insert is skipped because we did *not* get the lock, so the cache can't count it under that lock. A shared atomic counter would be contended exactly when it matters. `put` returns false, and the harness counts per thread.

### A reader gives up after 64 attempts on a slot
- **Why:** if the writer loses its CPU in the middle of a write, the slot stays invalid until it runs again. Waiting for that would be blocking under another name. A miss is always allowed.

### The slot table is a class of its own
- **Alternatives:** part of `v2_cache.cpp`.
- **Why:** deletion can then be tested directly, without steering the eviction policy towards the wanted case.

### The fences are checked with a model checker
- **Alternatives:** stress tests only.
- **Why:** with both fences deleted, all tests still pass on x86. herd7 shows that a torn copy is impossible with them and possible without. See `docs/02-seqlock.md`.
- **Cost:** it checks a small model, not the C++ code. Ubuntu's herd7 package lacks the memory-model files, so the six needed ones are in `tests/litmus/herd/`.

## Real traces

### Six public traces, and only the start of each
- **Traces:** Twitter clusters 52 (mostly reads, a few very popular keys) and 45 (weaker popularity), Meta's key-value cache, Meta's CDN, Wikipedia's CDN, Meta's block storage. Together: key-value, social network, CDN and storage.
- **Source:** the libCacheSim collection, https://github.com/cacheMon/cache_dataset, which has them all in one format. The original publishers are named in `bench/fetch_traces.sh`.
- **Alternatives:** the original files. Meta's have 4.7 GB each, and every publisher has another format.
- **Why the start:** the first 40 MB hold 4 to 5 million requests. The full files have up to 23 GB.
- **Cost:** a short trace has many first requests, which every policy misses. The storage trace ends at 45.0% misses even with the optimum. That squeezes all differences together. Twitter's files also hold only a random 10% of the keys of each cluster.

### Keys aren't hashed again
- **Why:** the spec wanted string keys to be hashed with our mixer. In this collection they are 64-bit hashes already, and a cache only cares whether two keys are equal.

### Every object is one entry, every request is a read
- **Alternatives:** count bytes, and treat writes separately.
- **Why:** versions 1 and 2 have a capacity in entries, and the paper also ignores object sizes for its main results (section 5.1).
- **Cost:** results per byte could differ, above all for the CDN traces. There, the median object has 16 KB (Wikipedia) or 33 KB (Meta), and the largest ones have megabytes or more. In Meta's CDN trace the size field is 32 bits and hits its limit, so its average means nothing. The sizes are in `real_traces_stats.csv`.

### What we found, compared with the paper
- **Agrees:** S3-FIFO beats LRU on both Twitter traces, on Meta's key-value trace and on Wikipedia, at every size.
- **Differs at first sight:** LRU wins on the storage trace at all sizes (by 1.1 to 3.6 points), and on Meta's CDN trace with the smallest cache (by 1.1).
- **The reason is in the paper.** Section 5.2, "Adversarial workloads for S3-FIFO": "Most objects in these traces are accessed only twice, and the second request falls out of the small FIFO queue S, which causes the second request to these objects to be cache misses."
- **Checked on our trace** (`tools/lru_only_hits.py`): with the 1% cache (21,708 entries, so S has 2,170), 87% of the hits that only LRU gets are the *second* request for a key. They come a median of 18,882 requests after the first one: too late for S, early enough for LRU. 45% of all keys that are requested again are requested exactly twice.
- **We didn't tune anything for this.** A larger S would help here and hurt elsewhere. The paper discusses adaptive queue sizes in section 6.2.
- **Not comparable directly:** the paper reports reductions against FIFO, over full traces and averaged over many of them. We have six prefixes.

## Version 3: handles

### Reference counts in one word, following HyperClockCache
- **Alternatives:** two counters in the word, as HyperClockCache has (references = taken minus released, and its popularity counter comes for free). Hazard pointers. Epochs.
- **Why:** one counter plus `freq` is easier to explain, and it fits S3-FIFO's counter from 0 to 3.
- **Cost:** until `freq` reaches 3, a hit needs one more atomic operation than in HyperClockCache.

### A lookup looks at the key before it raises the count, and again afterwards
- **Alternatives:** raise the count at once. HyperClockCache does that.
- **Why:** then a search that passes a slot doesn't write to it.
- **Cost:** a load more per hit. The second look is what makes it correct. See `docs/05-handles.md`.

### Everything except lookup and release takes the shard's lock
- **Alternatives:** lock-free inserts and evictions, like HyperClockCache.
- **Why:** three queues must stay consistent with each other. Under a lock that is simple.
- **Cost:** inserts wait for each other. In a block cache, each insert follows a disk read, which takes much longer.

### Capacity in bytes
- **What exactly:** S is evicted from if its charges make up at least 10% of the capacity. "M is full" means 90%. The ghost queue remembers keys whose charges add up to at most 90%, and never more keys than the table may hold entries. As in libCacheSim.
- **Check:** with every charge 1, the hits and misses are identical to the paper's pseudocode.

### Queue entries are (slot, generation)
- **Alternatives:** (key, generation), as in the spec.
- **Why:** entries never move here, so the slot is a direct reference, and eviction needs no search. Both fit into one 64-bit number, so the rings of versions 1 and 2 could be reused unchanged.
- **Cost:** at most 2^24 slots per shard. The generation has 40 bits and starts again after 10^12 inserts into one shard. A stale entry would have to survive that long to be confused, and even then the reference count protects the memory.

### Stale queue entries stay until eviction meets them or the queue is full
- **Details:** each ring has room for twice as many entries as the table allows. If it is full, all stale ones are thrown out. After that it is at most half full, so this happens at most once per that many erases.

### Replacing a key makes a new entry
- **Why:** the old one may be in use. The new one keeps its hit counter and its queue, and goes to the head.
- **Cost:** differs from versions 1 and 2, where an overwritten key keeps its place.

### Entries in use go back to the head of their queue
- **Alternatives:** treat being in use as a hit.
- **Why:** then a pinned entry would move to M only because eviction saw it at the wrong moment.
- **Cost:** if nearly everything is pinned, each insert scans the whole queue. HyperClockCache limits that effort (`eviction_effort_cap`). We don't.

### Over capacity: insert anyway, and standalone only if the table is full
- **The spec said:** if everything is in use, give out a standalone handle.
- **What RocksDB does:** `ChargeUsageMaybeEvictNonStrict` in `cache/clock_cache.cc` fails only if the *table* is full. If only the *bytes* don't fit, the entry goes into the table and the cache is over its capacity for a while. LRUCache does the same if the caller wants a handle. RocksDB's test `OverCapacity` requires it.
- **Why that makes sense:** the block is in memory in any case. In the table, others can find it.

### An insert never fails, unless `strict_capacity_limit` is on
- **Why:** `BlockBasedTable::PutDataBlockToCache` returns the status of the insert, `MaybeReadBlockAndLoadToCache` passes it on, and `RetrieveBlock` returns it to the reader. An error because of a full cache would make the user's `Get()` fail.

## The RocksDB adapter

### Only RocksDB 9.11
- **Why:** `rocksdb::Cache` changes with almost every release. With another version, CMake skips `rocksdb/`.

### What isn't supported
| Part of the interface | What we do | Why it is all right |
|---|---|---|
| Keys that don't have 16 bytes | `NotSupported` | HyperClockCache has the same rule. The block cache only uses 16. |
| Priorities | ignored | S3-FIFO learns from hits which blocks matter. |
| Secondary cache, compressed copies, `CreateContext` | ignored | Only used when a secondary cache is configured. |
| `hash_seed` | always 0 | It protects against many keys that collide on purpose, or in all caches at once. |
| Eviction callback | never called | Only used by RocksDB's tiered caches. |
| `SetCapacity` | works, but the table keeps its size | HyperClockCache has the same limit. |
| Number of shards | like LRUCache: at least 512 KB each, at most 64 | Our inserts take a lock, so more shards help. |

### RocksDB's own tests for caches
`cache/cache_test.cc` runs its tests once per cache type. Some expect different things from LRUCache and from HyperClockCache. Ours runs with both sets of expectations, through a patch to a copy (`rocksdb/cache_test.patch`): 25 tests as "clock", 26 as "LRU".

**22 of the 26 tests pass with at least one of the two.** Three of those pass with only one:

| Test | Passes as | Why not as the other |
|---|---|---|
| `HitAndMiss` | LRU | HyperClockCache keeps the old value when a key is inserted again. We replace it, like LRUCache. |
| `OverCapacity` | clock | LRUCache evicts when a handle is released. We do it at the next insert, like HyperClockCache. |
| `PinnedUsageTest` | clock | We allocate the table at the start, like HyperClockCache, so an empty cache already uses memory. |

**Four pass with neither:**

| Test | Why |
|---|---|
| `ExternalRefPinsEntries` | It hits a key several times, then inserts thousands of keys once, and expects the first key to be gone. **S3-FIFO keeps it, and that is its purpose:** one-time keys only pass through S. |
| `UsageTest` | It says that entries are 1 byte large, and then inserts 21 bytes. Our table and queues need about 200 bytes per entry, so nearly all of the 100 KB capacity goes there. With blocks of 4 KB it is about 5%. |
| `CacheUniqueSeeds` | Needs `hash_seed`. |
| `DefaultShardBits` | Needs RocksDB's internal class `ShardedCacheBase`. |

## db_bench

### Our own `main` instead of a patch
- **Why:** `db_bench` creates its cache through RocksDB's object registry (`--cache_uri`). `rocksdb/db_bench.cpp` registers ours and then calls RocksDB's `db_bench_tool`. No line of RocksDB is changed.

### The build in `third_party/` instead of `~/opt`
- **Why:** the library was already there, built in Release mode for the harness. Only `db_bench` itself had to be compiled.

### Sizes
- 16 million writes to random keys, 400 bytes each. That fills 10.1 million different keys, 4.0 GB in blocks of 4 KB. Cache: 512 MB, room for about 12% of the blocks. The machine has 7.6 GB, so nothing swaps.

### Not opened with `--readonly`
- **Why:** after a full compaction all data is in one level. RocksDB then reads through a shortcut (`CompactedDBImpl`) that doesn't count cache hits. Opened normally, with compactions switched off, it reads like a real database.

### The cache starts full, from a scan
- **Why:** starting empty, one thread couldn't fill 512 MB in the time of a run, and slower runs got a lower hit ratio.
- **Cost:** a scan is a hard start for S3-FIFO. After it, belady needs about 6 million requests to reach its final hit ratio (`db_bench_rounds.csv`). So its results with 1 and 8 threads are below what it reaches later. The parameters stayed as they were chosen before the results were known.

### The hit ratio comes from one thread
- **Why:** RocksDB's global counters can't be reset between two rounds. The counters of a thread start at 0 in each.
- **Check:** with 1, 24 and 96 threads, the sample was at most 0.3 points away from the total over all threads.

### Metadata counts against the capacity
- **Why:** it is RocksDB's default, and all three caches do it. In the harness it is switched off for RocksDB's caches, because with values of 64 bytes the bookkeeping would take most of the capacity.
- **Cost:** our table is larger than theirs. That is probably why belady's hit ratio is 0.3 points lower with uniform reads.

## Build

### GoogleTest is fetched and pinned
- **Why:** it is then compiled with the same sanitizer flags as our code. The version is the same on every machine.
