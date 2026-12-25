# Notes: S3-FIFO

Source: Yang, Zhang, Qiu, Yue, Vinayak, "FIFO queues are all you need for cache eviction", SOSP 2023.
https://jasony.me/publication/sosp23-s3fifo.pdf (sections 4.1 and 4.2, Algorithm 1)

Algorithm 1 is quoted line by line in `tools/ref_s3fifo.py`.

## Quotes from the text
- Sizes: "We choose S to use 10% of the cache space [...]. M then uses 90% of the cache space. The ghost queue G stores the same number of ghost entries (no data) as M."
- Threshold: "When S is full, the object at the tail is either moved to M if it is accessed more than once or G if not. And its access bits are cleared during the move."
- G: "When G is full, it evicts objects in FIFO order."
- M: "Objects that have been accessed at least once are reinserted with one bit set to 0 (similar to decreasing frequency by 1)."
- Forgetting ghosts: "A ghost entry is removed from the hash table when the object is requested or during hash collision."

## Text, pseudocode and libCacheSim compared
libCacheSim: https://github.com/1a1a11a/libCacheSim, `libCacheSim/cache/eviction/S3FIFO.c`, develop branch, read 2026-12-25.

| Question | Text | Algorithm 1 | libCacheSim |
|---|---|---|---|
| Hits needed to move from S to M | more than one | `freq > 1` | `freq >= 2` (the same) |
| Size of G | same number as M | not given | 90% of the cache size (the same) |
| freq after moving to M | cleared | not mentioned, so kept | set to 0 on insertion |
| Ghost hit removes the key from G | yes | not mentioned, so no | yes |

belady follows Algorithm 1 in all rows. What that costs is in `docs/decisions.md`.
