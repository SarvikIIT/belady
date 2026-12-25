"""convert_trace.py: turns a trace in oracleGeneral format into the .bin format of our tools.

Usage: python3 -I bench/convert_trace.py NAME INPUT.zst OUTPUT.bin

Writes the object ids of the first 5 million requests, 8 bytes each, and prints one CSV row about
them (the columns are in COLUMNS). The input may be cut off anywhere.

One request in the input takes 24 bytes: time (4), object id (8), object size (4), and the position
of the object's next request (8). The ids are already 64-bit hashes of the original keys. We don't
hash them again: a cache only cares whether two keys are equal.
"""
import sys
from compression import zstd
from pathlib import Path

import numpy as np

REQUESTS = 5_000_000
COLUMNS = ("trace,requests,unique_keys,requested_once,mean_bytes,median_bytes,p99_bytes,max_bytes,"
           "hours")
RECORD = np.dtype([("time", "<u4"), ("id", "<u8"), ("size", "<u4"), ("next", "<i8")])
assert RECORD.itemsize == 24


def read(path):
    data = zstd.ZstdDecompressor().decompress(Path(path).read_bytes(),
                                              max_length=REQUESTS * RECORD.itemsize)
    return np.frombuffer(data, RECORD, count=min(len(data) // RECORD.itemsize, REQUESTS))


def main():
    if sys.argv[1:] == ["--header"]:
        print(COLUMNS)
        return
    name, source, target = sys.argv[1:]
    requests = read(source)
    requests["id"].astype("<u8").tofile(target)
    # Statistics per object, not per request: what one would store.
    _, first, times = np.unique(requests["id"], return_index=True, return_counts=True)
    sizes = requests["size"][first]
    print(name, len(requests), len(first), f"{np.mean(times == 1):.4f}", f"{sizes.mean():.0f}",
          f"{np.median(sizes):.0f}", f"{np.percentile(sizes, 99):.0f}", sizes.max(),
          f"{(int(requests['time'][-1]) - int(requests['time'][0])) / 3600:.1f}", sep=",")


if __name__ == "__main__":
    main()
