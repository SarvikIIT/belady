# Every atomic operation, and why its order is enough

Every atomic operation in the code: its memory order, why that order is enough, and what would break with a weaker one.

`tests/atomics_doc.py` checks that this page lists every atomic operation in `src/`, `bench/` and `rocksdb/` with its current line number.

**How to read "if it were weaker":** what could go wrong with a weaker order, on hardware or with a compiler that uses the freedom. `relaxed` can't be weakened. Those rows say why nothing stronger is needed.

## The two arguments that come up again and again

1. **"The lock does it."** A location that is only written while holding a mutex needs no ordering of its own between writers. `unlock` (release) and the next `lock` (acquire) already order everything.
2. **"Validation does it."** Readers may load anything in any order, as long as the sequence check afterwards rejects every bad combination. All the ordering is in the four operations around the data.

---

## The seqlock: `src/seqlock.h`

The core of the project. `s` is the old, even sequence number.

| Where | Operation | Order | Why it is enough | If it were weaker |
|---|---|---|---|---|
| seqlock.h:123 | writer: load `seq` | relaxed | Only the holder of the shard's lock writes `seq`. The lock orders the writers. | - |
| seqlock.h:125 | writer: `seq = s + 1` | relaxed | The fence in the next row orders it before the data. | - |
| seqlock.h:128 | writer: fence | release | Pairs with the reader's fence at :85. A reader that saw any data written after this fence must then also see `s + 1`. | New data becomes visible while `seq` is still `s`. A reader copies half-written data, sees `s` twice, and accepts it. |
| seqlock.h:133 | writer: `seq = s + 2` | release | Pairs with the acquire load at :95. Who sees `s + 2` sees all the data. | A reader sees `s + 2`, but still old data for some words, and accepts a mix. |
| seqlock.h:95 | reader: first load of `seq` | acquire | Pairs with :133. | The data loads could happen before it, and return values older than the number says. |
| seqlock.h:98 | reader: load `occupied` | relaxed | Validation: between the acquire load at :95 and the fence at :85. | - |
| seqlock.h:99 | reader: load `key` | relaxed | The same. | - |
| seqlock.h:110 | reader: load a word of the value | relaxed | The same. | - |
| seqlock.h:85 | reader: fence | acquire | Keeps the loads of the data before the second load of `seq`. Pairs with the writer's fence at :128. | The second load of `seq` could happen before the copy is finished. A write in between goes unnoticed. |
| seqlock.h:87 | reader: second load of `seq` | relaxed | The fence before it does the ordering. | - |

**The interleaving without the writer's fence** (`seq` is 4, the value is `old, old`):

```
writer                                   reader
data[0] = new    (moved up, allowed)
                                         s1 = 4
                                         copies new, old
                                         s2 = 4          4 == 4 and even: accepted, but torn
seq = 5
data[1] = new
seq = 6
```

**The interleaving without the reader's fence:**

```
writer                                   reader
                                         s1 = 4
                                         copies data[0]: old
                                         s2 = 4          (moved up, allowed)
seq = 5
data[0] = new, data[1] = new
seq = 6
                                         copies data[1]: new      s1 == s2: accepted, but torn
```

**Why not `seq.store(s + 1, release)` instead of the writer's fence?** A release store orders the operations *before* it. The data is stored *after* it, and may still move up. A release *fence* orders everything before it (here: the store of `s + 1`) ahead of all *later stores*.

**Why not an acquire load instead of the reader's fence?** The mirror image: an acquire load orders the operations *after* it. The data was loaded *before* it, and may still move down.

**What the standard says** ([atomics.fences] in the C++ standard): a release fence A synchronizes with an acquire fence B if there are atomic operations X and Y on the same object, where A is sequenced before X, X modifies the object, Y is sequenced before B, and Y reads the value written by X. Here X is any store of the data and Y any load of it. So one torn word is enough to make the reader see `s + 1`.

**Why the data is atomic:** a plain load that runs at the same time as a plain store is a data race, which is undefined behaviour, even if the result is thrown away.

**How this was checked:** not by the stress tests and not by ThreadSanitizer. **Neither can find a missing fence.** All accesses are atomic, so there is no data race to report, TSan ignores `atomic_thread_fence`, and an x86 CPU never does these reorderings. With both fences deleted, all tests still pass. The evidence is `tests/litmus/`: the model checker herd7 shows that a bad copy is impossible with the fences and possible without either of them.

---

## The slot table: `src/slot_table.h`

| Where | Operation | Order | Why it is enough |
|---|---|---|---|
| slot_table.h:79 | insert: `occupied = 1` | relaxed | Inside a `SlotWrite`, which orders all stores for the readers (:128 and :133 in seqlock.h). |
| slot_table.h:80 | insert: `key` | relaxed | The same. |
| slot_table.h:81 | insert: `freq = 0` | relaxed | The same. A late hit counted for the previous key can overwrite it. That is harmless. |
| slot_table.h:107 | erase: `occupied = 0` | relaxed | Inside a `SlotWrite`. |
| slot_table.h:108 | erase: `freq = 0` | relaxed | Inside a `SlotWrite`. |
| slot_table.h:159 | store a word of the value | relaxed | Inside the caller's `SlotWrite`. |
| slot_table.h:168 | move an entry: load and store each word | relaxed | The load reads the writer's own data. The store is inside a `SlotWrite`. |
| slot_table.h:180 | writer: load `occupied` | relaxed | The lock: only lock holders write it. |
| slot_table.h:183 | writer: load `key` | relaxed | The lock. |
| slot_table.h:115 | writer: load `freq` | relaxed | Only a hint for the eviction policy. Any value from 0 to 3 is acceptable. |
| slot_table.h:118 | writer: store `freq` | relaxed | The same. It may overwrite a reader's update, or the other way round. |
| slot_table.h:148 | reader: load `freq` | relaxed | The same. |
| slot_table.h:151 | reader: `freq + 1` | relaxed | The same. |

**Why is `freq` not increased with `fetch_add`?** Two readers can both read 1 and both write 2, and one hit is lost. That doesn't matter: `freq` only says "popular or not". `fetch_add` locks the cache line for tens of cycles, and it couldn't stop at 3 by itself.

---

## The cache: `src/v2_cache.cpp`

| Where | Operation | Order | Why it is enough |
|---|---|---|---|
| v2_cache.cpp:43 | `size()`: load `resident_` | relaxed | An approximate number. Nothing else is read because of it. |
| v2_cache.cpp:73 | writer: load `resident_` | relaxed | The lock: only lock holders write it. |
| v2_cache.cpp:81 | writer: `resident_ + 1` (load, store) | relaxed | The lock. No `fetch_add` needed, because there is only one writer at a time. |
| v2_cache.cpp:128 | writer: `resident_ - 1` (load, store) | relaxed | The lock. |

---

## The handles of version 3: `src/handle_slot.h`

All state is in one atomic word: references, `freq`, and Empty, Busy, Visible or Erased. The protocol and its traps: [05-handles.md](05-handles.md).

| Where | Operation | Order | Why it is enough | If it were weaker |
|---|---|---|---|---|
| handle_slot.h:178 | writer: store "Visible" | release | Publishes the key and the object. Pairs with :118. | A reader gets a reference, but still sees the old key or object. |
| handle_slot.h:118 | reader: references `+ 1` | acquire | Pairs with :178. The `+1` and `-1` of others in between don't break the pair: they are read-modify-writes and belong to the *release sequence*. | The same. |
| handle_slot.h:141 | reader: references `- 1` | release | Pairs with the acquire at :159. Everything we did with the object happens before its destruction. | The evictor destroys the object while our last reads are still going on. |
| handle_slot.h:159 | evictor: "Visible or Erased, 0 references" -> Busy (success) | acquire | Pairs with the `-1` of *every* reader that has left, again through the release sequence. | As in the row before. |
| handle_slot.h:159 | the same (failure) | relaxed | We only look at the value and try again. | - |
| handle_slot.h:112 | reader: first look at the state | relaxed | Only a hint. The value returned by :118 decides. | - |
| handle_slot.h:95 | load the key | relaxed | In the first look a hint. In the second look we hold a reference, and :118 has ordered this load after the store of the key. | - |
| handle_slot.h:131 | reader: `freq + 1` | relaxed | Only a hint for the policy. A failed exchange loses one hit. | - |
| handle_slot.h:152 | evictor: load the word | relaxed | A first guess. The exchange checks it. | - |
| handle_slot.h:171 | erase: Visible -> Erased | relaxed | Publishes no data. The entry itself doesn't change. | - |

**Checked with herd7:** `tests/litmus/refcount.litmus` gives "never". Without the second look, or with a relaxed `+1`, a reader can use the wrong object. With a relaxed `-1`, there is a data race between a reader and the destruction. **ThreadSanitizer helps here too,** unlike with the seqlock: the object is a plain variable, and there are no fences. Each of the four acquire and release orders in the table was weakened to relaxed in turn, and the stress tests under ThreadSanitizer failed every time.

**Why may a stray `+1` not be taken back?** See `refcount_stray_undone.litmus`: the reader finds the slot Busy, a new entry is published, and then the reader subtracts 1 from the count of an entry that it never held.

---

## The cache of version 3: `src/handle_cache.cpp`

| Where | Operation | Order | Why it is enough |
|---|---|---|---|
| handle_cache.cpp:101 | `ref()`: one more reference | relaxed | The caller already holds one, so nothing can happen to the entry. `std::shared_ptr` does the same. |
| handle_cache.cpp:524 | last release of a standalone entry | acquire | Pairs with the release `- 1` of the other holders, before the object is destroyed. |
| handle_cache.cpp:92 | lookup: is anything stored behind this slot? | relaxed | An outdated 0 means a miss, which a cache may report. |
| handle_cache.cpp:38 | writer: the state of a slot | relaxed | The lock: only its holder changes the state. |
| handle_cache.cpp:43 | writer: `freq` | relaxed | Only a hint. |
| handle_cache.cpp:413 | writer: `freq - 1` | relaxed | Only a hint. It can't go below 0, because only the holder of the lock lowers it. |
| handle_cache.cpp:472 | writer: load `passed_by` | relaxed | The lock. |
| handle_cache.cpp:482 | writer: `passed_by + 1` | relaxed | The lock orders writers, and for readers see handle_cache.cpp:92. |
| handle_cache.cpp:553 | writer: `passed_by - 1` | relaxed | The same. |
| handle_cache.cpp:487 | writer: key, first half | relaxed | Published by the release store in handle_slot.h:178. |
| handle_cache.cpp:488 | writer: key, second half | relaxed | The same. |
| handle_cache.cpp:556 | writer: Busy -> Empty | relaxed | Readers read nothing from an Empty slot, and the next insert takes the lock. |
| handle_cache.cpp:562 | standalone entry: key, first half | relaxed | Nobody else knows the entry yet. |
| handle_cache.cpp:563 | standalone entry: key, second half | relaxed | The same. |
| handle_cache.cpp:564 | standalone entry: the word | relaxed | The same. |
| handle_cache.cpp:186 | `set_capacity`: store | relaxed | One number that is only reported. The shards have their own, under their locks. |
| handle_cache.cpp:226 | `capacity()`: load | relaxed | The same. |
| handle_cache.cpp:260 | for tests: sum of `passed_by` | relaxed | Only called when nobody else uses the cache. |
| handle_cache.cpp:579 | `pinned_usage()`: load the word | relaxed | An approximate number while others are working. |
| belady_cache.cpp:103 | `NewId()`: next number | relaxed | Each caller gets another number. Nothing else is ordered by it. |

---

## The locks: `src/locks.h`

| Where | Operation | Order | Why it is enough | If it were weaker |
|---|---|---|---|---|
| locks.h:61 | spin lock: `exchange(true)` | acquire | Pairs with the release at :66. The new owner sees everything that the last one wrote. | Reads inside the critical section could happen before the lock is taken, and see old data. |
| locks.h:54 | spin lock: wait loop | relaxed | Only decides when to try again. The exchange does the ordering. | - |
| locks.h:66 | spin lock: `store(false)` | release | Publishes the critical section. | Its writes could become visible after the lock looks free. The next owner works with old data. |
| locks.h:80 | ticket lock: take a number | relaxed | Any atomic read-modify-write gives out different numbers. The next row does the ordering. | - |
| locks.h:82 | ticket lock: wait for the number | acquire | Pairs with the release at :97. | As at :61. |
| locks.h:87 | ticket lock, `try_lock`: load `now_serving_` | acquire | Pairs with :97. If the lock is free, this read the last owner's release. | As at :61. |
| locks.h:89 | ticket lock, `try_lock`: take the number (success) | relaxed | As at :80. | - |
| locks.h:90 | the same (failure) | relaxed | Nothing is done with the value. | - |
| locks.h:96 | ticket lock, `unlock`: load `now_serving_` | relaxed | Only the owner writes it, so this is our own value. | - |
| locks.h:97 | ticket lock, `unlock`: store it + 1 | release | Publishes the critical section. | As at :66. |
| locks.h:37 | `cpu_relax()` on other CPUs: signal fence | seq_cst | Only stops the compiler from removing the loop. Produces no instruction. Never used on x86-64 or ARM64. | - |

**Why no `seq_cst` in the locks?** `seq_cst` adds one global order over all such operations. A lock only needs the order between one unlock and the next lock.

---

## The benchmark: `bench/harness.cpp`

| Where | Operation | Order | Why it is enough |
|---|---|---|---|
| harness.cpp:283 | worker: load `stop` | relaxed | Only says when to end. The results are read after `join`, which orders everything. |
| harness.cpp:299 | main: `stop = true` | relaxed | The same. |

---

## On x86 and on ARM

| | x86-64 | ARM64 |
|---|---|---|
| relaxed load or store | `mov` | `ldr` / `str` |
| acquire load | `mov` | `ldar` (or `ldapr`) |
| release store | `mov` | `stlr` |
| acquire or release fence | no instruction | `dmb ishld` / `dmb ish` |
| `exchange` | `xchg` (always a full barrier) | `swpa` |

On x86, the whole read path of the seqlock compiles to plain loads. The orders still matter there: without them, the *compiler* may reorder.
