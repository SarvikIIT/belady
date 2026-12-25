"""lru_only_hits.py: on a real trace, what do the requests look like that LRU hits and S3-FIFO misses?

Usage: python3 tools/lru_only_hits.py HITRATIO_BINARY TRACE.bin CAPACITY

Prints one CSV row (columns below). It explains the results on the traces where LRU wins; see
docs/decisions.md, "Real traces". Distances are counted in requests, not in different keys.
"""
import subprocess
import sys
from pathlib import Path

import numpy as np

COLUMNS = ("trace,capacity,lru_only_hits,s3fifo_only_hits,lru_only_second_request,"
           "s3fifo_only_second_request,lru_only_median_distance,keys_requested_exactly_twice")


def sequence(tool, policy, path, capacity):
    out = subprocess.run([tool, "--sequence", policy, path, capacity], check=True,
                         capture_output=True).stdout
    return np.frombuffer(out.strip(), "S1") == b"h"


def main():
    if sys.argv[1:] == ["--header"]:
        print(COLUMNS)
        return
    tool, path, capacity = sys.argv[1:]
    keys = np.fromfile(path, "<u8")
    # For each request: how often its key was requested before, and how long ago the last time was.
    order = np.argsort(keys, kind="stable")
    ordered = keys[order]
    new_key = np.r_[True, ordered[1:] != ordered[:-1]]
    start = np.maximum.accumulate(np.where(new_key, np.arange(len(keys)), 0))
    nth, distance = np.empty(len(keys), int), np.zeros(len(keys), int)
    nth[order] = np.arange(len(keys)) - start + 1
    distance[order[1:]] = np.where(new_key[1:], 0, order[1:] - order[:-1])
    _, times = np.unique(keys, return_counts=True)

    lru = sequence(tool, "lru", path, capacity)
    s3fifo = sequence(tool, "s3fifo", path, capacity)
    lru_only, s3fifo_only = lru & ~s3fifo, s3fifo & ~lru
    print(Path(path).stem, capacity, lru_only.sum(), s3fifo_only.sum(),
          f"{np.mean(nth[lru_only] == 2):.3f}", f"{np.mean(nth[s3fifo_only] == 2):.3f}",
          int(np.median(distance[lru_only])), f"{np.mean(times[times > 1] == 2):.3f}", sep=",")


if __name__ == "__main__":
    main()
