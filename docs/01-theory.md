# Theory: eviction, preemption, and the C++ memory model

Three topics, in the order in which the code needs them.

## 1. Which entry should a cache throw out?

### LRU and its problem
LRU (least recently used) keeps the entries in a list ordered by last use. A hit moves the entry to the front, and a full cache evicts from the back.

That has two costs:
- **Every hit changes shared data.** Moving a list node rewrites several pointers. Two threads doing that at once would break the list, so even a *read* needs the lock.
- **Every new key gets a full trip through the list.** A key that is requested once and never again still pushes everything else one step closer to the exit. A scan over many cold keys can empty the cache of everything useful.

### FIFO
FIFO evicts in the order of insertion. A hit changes nothing, which is ideal for many threads. But plain FIFO also evicts popular entries just because they are old, so it misses more often.

### S3-FIFO
S3-FIFO (Yang et al., SOSP 2023) keeps the cheap hits of FIFO and fixes the misses with three queues:

| Queue | Size | Holds | Role |
|---|---|---|---|
| S (small) | 10% | entries | a trial period for new keys |
| M (main) | 90% | entries | keys that proved useful |
| G (ghost) | as many as M | keys only | remembers what S threw out recently |

Each entry also has a counter `freq`, from 0 to 3. A hit adds 1 and does nothing else.

**One-hit wonders.** In a skewed workload, most *different* keys are requested only once in any short period. S catches them: a key that reaches the end of S with fewer than two hits is dropped after passing through 10% of the cache instead of all of it. That is why a scan does little damage.

**The ghost queue.** S is short, so it sometimes drops a key that would have been requested again a little later. G remembers the key without its value. If it comes back while G still knows it, it goes straight into M.

**M gives second chances.** At the end of M, an entry with `freq > 0` goes back to the front with `freq - 1`. Only an entry with `freq = 0` leaves. An entry that was hit three times survives three more rounds.

**The upper bound.** Belady's MIN evicts the key whose next use is furthest in the future. It needs to know the future, so no real cache can use it, but it shows how much room is left. `bench/results/hitratio.png` has all three.

**Read next:** `src/s3fifo.cpp`. It is about 60 lines of policy, in the order of the paper's Algorithm 1.

## 2. Why one slow thread makes the others slow

A sharded cache with a mutex per shard is fast *on average*, because the lock is held for well under a microsecond. The trouble is in the slowest requests.

The kernel gives each thread a time slice and may take the CPU away at any moment, including while the thread holds a lock:

```
thread A   [lock][work....|          not running           |....work][unlock]
                          ^ the kernel gives the CPU to another thread
thread B        wants the lock, waits.......................................[lock]
thread C              wants the lock, waits.................................  ....[lock]
```

B and C wait for as long as A is off the CPU. That can be milliseconds, thousands of times longer than the work itself. This is **lock-holder preemption**. It gets common when there are more threads than CPUs.

It doesn't show in the average, because it hits few requests. It shows in the high percentiles, such as p99.9: the time that 1 request in 1000 exceeds.

**What each kind of lock does about it** (OSTEP chapter 28):

| Lock | While waiting | When the owner loses its CPU |
|---|---|---|
| mutex (futex) | sleeps; the kernel wakes it up | waiters free their CPUs, so the owner may run again soon. But sleeping and waking cost microseconds. |
| spin lock | burns CPU | waiters use up their own time slices for nothing, and may be what keeps the owner from running |
| ticket lock | burns CPU, in a fixed order | the same, and worse: the lock can only go to the next ticket. If that thread isn't running, nobody gets a free lock. |

**The way out:** don't need the lock. If readers never wait for a lock, it doesn't matter to them who holds one. `docs/v1-results.md` measures the problem and `docs/03-v2.md` describes the solution.

## 3. The C++ memory model in one page

### Data races
If two threads access the same normal variable at the same time and at least one writes, that is a **data race**: undefined behaviour. Not "you may get an old value", but no guarantees at all. `std::atomic` variables are the exception. They may be accessed by several threads at once.

### Reordering
Atomic doesn't mean ordered. The compiler and the CPU may both reorder operations on *different* variables, as long as a single thread can't tell. Another thread can:

```
thread 1:  data = 42;  ready = 1;        thread 2:  if (ready == 1) print(data);
```

With relaxed atomics, thread 2 may print an old value of `data`.

### The orders that this project uses

| Order | On | Meaning |
|---|---|---|
| `relaxed` | any operation | atomic, but no ordering with other variables |
| `release` | a store | everything written *before* it in this thread is visible to whoever reads this value with acquire |
| `acquire` | a load | everything *after* it in this thread sees what was written before the matching release |

A release store and an acquire load that reads its value form a **synchronizes-with** pair. That gives a **happens-before** relation: all the writes before the store come before all the reads after the load. An `unlock()` and the next `lock()` are exactly such a pair.

Both are one-sided:
- Release stops *earlier* operations from moving *down* past it. *Later* ones may still move up.
- Acquire stops *later* operations from moving *up* past it. *Earlier* ones may still move down.

### Fences
`atomic_thread_fence` orders operations without being tied to one variable:
- A **release fence** keeps everything before it ahead of all *stores after* it.
- An **acquire fence** keeps all *loads before* it ahead of everything after it.

A seqlock needs exactly those two directions, which a release store and an acquire load can't give. `docs/02-seqlock.md` goes through it.

### x86 and ARM
x86 never reorders a load with another load, or a store with another store. There, release stores, acquire loads and both fences above need no extra instruction. They only stop the *compiler*. ARM does reorder them, so the same code compiles to real barriers there.

The practical consequence: **code with a missing fence can run correctly on x86 for years.** Passing tests on such a machine proves nothing about the orders.

**Read next:** Jeff Preshing's posts "Acquire and Release Semantics" and "Acquire and Release Fences" (preshing.com).
