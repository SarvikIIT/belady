# The seqlock

Code: `src/seqlock.h`. Every memory order: `docs/atomics.md`. Proof: `tests/litmus/`.

## The idea
One writer changes a slot. Many readers want a consistent copy of it, without ever waiting for the writer or slowing each other down.

A normal lock makes readers *write* (to take the lock), and that alone makes cores fight over a cache line. A seqlock lets readers only read. The slot has a sequence number that the writer changes before and after each write:

- **even:** nobody is writing
- **odd:** a write is in progress

A reader copies the data, and accepts the copy only if it saw the same even number before and after.

```
time ->
writer            [seq = 5] [ write the data ] [seq = 6]
reader A   [seq: 4][copy][seq: 4]                             valid: finished before the write
reader B      [seq: 4][copy..........][seq: 5]                retry: the write began meanwhile
reader C                      [seq: 5]                        retry: a write is in progress
reader D                                          [seq: 6][copy][seq: 6]   valid
```

Seqlocks are used for exactly this in the Linux kernel (the system time) and in trading systems (market-data snapshots): one writer, many readers, small data.

## The code, and why each order is there

```
writer                                   reader
1  seq = s + 1       relaxed             5  s1 = seq           acquire
2  release fence                         6  copy the data      relaxed
3  write the data    relaxed             7  acquire fence
4  seq = s + 2       release             8  s2 = seq           relaxed
                                            valid if s1 == s2 and even
```

Two things must never happen.

**Mistake 1: the reader sees new data but the old number.** It would accept a copy with parts of an unfinished write.
Lines 2 and 7 prevent it. If line 6 reads any value written in line 3, the two fences synchronize ([atomics.fences] in the C++ standard). So line 1 happens before line 8, and line 8 must see `s + 1` or something later. The numbers differ, and the copy is thrown away.

**Mistake 2: the reader sees the new even number but old data.**
Lines 4 and 5 prevent it, as a normal release/acquire pair. If line 5 reads `s + 2`, then all of line 3 happened before line 6.

## The two classic mistakes

**"A release store in line 1 instead of the fence."** Release keeps *earlier* writes above the store. The data is written *later*, and nothing stops it from moving up, above line 1. Then a reader sees new data while the number is still the old even one. That is mistake 1.

**"An acquire load in line 8 instead of the fence."** The mirror image. Acquire keeps *later* reads below the load. The data was read *earlier*, and may move down, below line 8. The check then happens before the copy is complete.

herd7 confirms both (`seqlock_release_store.litmus` and `seqlock_acquire_load.litmus`).

## Why the data must be atomic
Even though a bad copy is thrown away, the read itself happened while another thread was writing. For normal variables that is a data race, so undefined behaviour. The compiler may assume that it never happens, for example by reading a value twice and assuming that both are equal. With relaxed atomics it is defined, and on x86 and ARM a relaxed 8-byte load is just a normal load. This is the main point of Boehm's paper.

The same reasoning is why the value is copied word by word and not with one big `memcpy` from the slot.

## What the tests can and can't show

| | Finds a missing validation | Finds a missing fence |
|---|---|---|
| Stress tests on x86 | yes | **no**: x86 doesn't do these reorderings |
| ThreadSanitizer | no data race exists, since all is atomic | **no**: it ignores `atomic_thread_fence` |
| Stress tests on ARM | yes | perhaps, by luck |
| herd7 (model checker) | yes | **yes** |

This was checked: with both fences removed, every test in this repository still passes. So the proof comes from herd7. It goes through all executions that the C11 model allows, on any hardware:

```
$ tests/litmus/run.sh
seqlock                    wrong data: Never      (expected: Never)
seqlock_nofence            wrong data: Sometimes  (expected: Sometimes)
seqlock_no_writer_fence    wrong data: Sometimes  (expected: Sometimes)
seqlock_no_reader_fence    wrong data: Sometimes  (expected: Sometimes)
seqlock_release_store      wrong data: Sometimes  (expected: Sometimes)
seqlock_acquire_load       wrong data: Sometimes  (expected: Sometimes)
```

Its limit: it checks a small model of the protocol (one write, one read, two words of data), not the C++ code itself. That the code matches the model is checked by reading.

## Limits of a seqlock
- **Small data only.** The reader copies everything, and the longer the copy takes, the more often a write gets in the way.
- **No pointers.** A pointer read from the slot may point to freed memory by the time it is followed, and the check comes too late. Here the value itself is in the slot, and slots are never freed.
- **Writers win.** A steady stream of writes could make a reader retry forever. `SlotTable` gives up after 64 attempts and reports a miss.
- **One writer at a time.** Here the shard's mutex takes care of that.

