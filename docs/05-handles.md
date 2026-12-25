# Version 3: handles instead of copies

**Read with it:** `src/handle_slot.h` (the protocol, 150 lines), then `src/handle_cache.h` and `.cpp`.

## 1. Why version 2 isn't enough

Version 2 copies the value on every hit. That is fine for 64 bytes. RocksDB's block cache holds blocks of 4 KB and more, and the reader needs the block for a while: it searches it, and an iterator may stay in it for minutes. So:
- the cache stores a **pointer** to the block, not the block
- a lookup returns a **handle**. While someone holds it, the block must not be freed

A seqlock can't do that. It tells a reader *afterwards* that something changed. For a copy that is early enough. For a pointer it is too late: the reader has already followed it into freed memory.

So readers must announce themselves *before* they use the block: a **reference count**.

## 2. One atomic word decides everything

```
 bits 63..4: references      bits 3..2: freq      bits 1..0: state
```

| State | Meaning |
|---|---|
| Empty | free |
| Busy | the holder of the lock is filling or emptying the slot |
| Visible | lookups may take references |
| Erased | gone for lookups, but somebody still holds it |

**Why one word and not three variables?** Eviction must ask "is it visible, and does nobody hold it?" and take it away *in the same instant*. With two variables, a reader could come in between.

## 3. The protocol

```
lookup                                         evict (holds the shard's lock)
------                                         ------------------------------
1. look at state and key       (a hint only)   compare-and-swap:
2. word += one reference       acquire           Visible and 0 references -> Busy     acquire
3. LOOK AGAIN at state and key                 destroy the object, fill in the new one
   right one: use the object                   word = Visible, 0 references           release
   wrong one: give the reference back
...
release: word -= one reference release
```

**Why look again?** Between steps 1 and 2 the slot can get a new entry:

```
reader                                 evictor
key is A: right
                                       takes the slot (0 references), stores B
references + 1    -> holds B!
uses the object of B, thinking it's A
```

After step 2 nobody can take the slot away any more. So only the second look counts. The first one just avoids writing to the cache lines of slots that we only pass.

**The two orders that matter**

| Operation | Order | Without it |
|---|---|---|
| lookup: `+1` | acquire, pairs with "store Visible" | The reader has a reference to the new entry, but still sees the old key or object. |
| release: `-1` | release, pairs with the evictor's compare-and-swap | The evictor destroys the object while the last reads of it are still going on. |

`tests/litmus/refcount*.litmus` proves both for a small model, together with the second look. Take away any of the three, and herd7 finds a wrong result or a data race.

**Compare it with `std::shared_ptr`:** copying one is relaxed, because you already hold a reference. Dropping one is release, and the last one synchronizes before the delete. The same rules, and one more: with a `shared_ptr` you can't take a reference from *nothing*. Here a lookup does, and that's why it must look again.

## 4. Three traps

**A `+1` that arrives too late.** The entry went away between steps 1 and 2, and the state is Busy or Empty. The reader must *not* subtract its 1 again: the next insert overwrites the whole word, and a subtraction after that would steal somebody else's reference. So stray counts stay in empty slots, and nobody looks at them.

**Erasing an entry that is in use.** The order is: first mark it Erased, then check whether anyone holds it. The other way round:

```
eraser: "a reader holds it"            reader: leaves. "Not erased, nothing to do"
eraser: marks it Erased                -> nobody ever frees it
```

**Who frees an erased entry?** The reader whose release brings the count to 0. It takes the shard's lock and does a compare-and-swap from "Erased, 0 references" to Busy. If two think they are the last one, only one succeeds.

## 5. The cache around it

**Entries can't move**, because a handle is a pointer to a slot. Version 2 closes gaps by moving entries. Here each slot counts how many entries were stored *behind* it because it was taken (`passed_by`). A search stops at a slot where that is 0. HyperClockCache does it the same way ("displacements").

**The capacity is in bytes.** S gets 10%, M 90%, and the ghost queue remembers entries that add up to 90%. With a charge of 1 for everything, it behaves exactly like versions 1 and 2, and the exact-sequence test checks that.

**Erasing leaves stale queue entries.** An entry can be anywhere in a FIFO queue, and finding it would take long. So its place stays, and the slot's **generation number** changes. When eviction gets there and the numbers differ, it goes on. If stale entries ever fill a queue, it is cleaned under the lock.

**Entries in use can't be evicted.** They go back to the head of their queue. If S has nothing to give, M is tried, and the other way round.

**Objects are destroyed after unlocking.** Freeing takes time, and the callback may call the cache again.

## 6. When there is no room

What if everything is in use? An error looks natural, and my first version of the spec wanted one. **It would have made reads fail.** RocksDB's read path hands the status of the insert to the user's `Get()`. So `rocksdb::Cache` promises that inserts never fail, unless `strict_capacity_limit` is on. (The places in RocksDB's code: [decisions.md](decisions.md).)

| Situation | What happens |
|---|---|
| The bytes don't fit, the caller wants a handle | It is inserted anyway. The block exists in any case, and others may as well find it. The next insert evicts more. |
| The table is full, the caller wants a handle | A **standalone handle**: an entry on the heap that lookups can't find. It is freed on the last release. |
| The caller wants no handle | The object is destroyed at once, as if it had been evicted immediately. |

## 7. What it costs, compared with version 2

- **Every hit writes to the entry's cache line twice**, for +1 and -1. If all cores read the same popular key, they fight over that line. Version 2 only reads it.
- **Inserts wait for the shard's lock.** But the lock is only held for the bookkeeping, not for copying a value.
- In return: no copy, values of any size, and pointers that stay valid as long as you like.

| | Version 2 | Version 3 |
|---|---|---|
| A hit returns | a copy | a pointer, until released |
| A reader protects itself | by checking afterwards | by announcing itself before |
| A reader writes to shared memory | almost never | twice per hit |
| Good for | small, very popular values | large values |

## 8. What was measured

**In our harness**, where a miss costs almost nothing (read-heavy, 24 threads):

| | Mops/s | p50 µs | p99.9 µs | p99.9 µs, hits only |
|---|---|---|---|---|
| HyperClockCache | 70.0 | 0.24 | 2.7 | 1.2 |
| Version 3 | 22.4 | 0.22 | 82 | 0.8 |

Hits are as fast as HyperClockCache's. Inserts wait for the lock, and that ruins the total.

**Inside RocksDB**, where a miss reads from the disk (skewed reads, 24 threads):

| | reads/s | hit ratio |
|---|---|---|
| HyperClockCache | 308,000 | 48.8% |
| Version 3 | 307,000 | 53.9% |

The same lock costs nothing you could see, because the disk takes about 100 µs and more. The better policy gives more hits. But the throughput is only level at 24 threads. At 96 the median is 10% higher, with overlapping ranges.

**The lesson:** the same code loses by a factor of 3 in one benchmark and keeps up in the other. What a miss costs decides what matters.

## 9. Questions and answers
1. Draw the interleaving that the second look prevents.
2. Which operation pairs with which, and what goes wrong without each?
3. Why isn't a stray `+1` taken back?
4. Why "mark as erased, then check the count" and not the other way round?
5. Why does an insert return a handle even if there is no room at all?
6. When would you choose version 2, and when version 3?
7. Version 3's inserts wait for a lock. Why does that hurt in the harness, and not in RocksDB?
