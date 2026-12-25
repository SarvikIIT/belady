"""ref_lru.py: the reference LRU that the C++ LRU must match, request by request.

Usage: python3 tools/ref_lru.py CAPACITY TRACE     prints one h (hit) or m (miss) per request
"""
import sys
from collections import OrderedDict

from ref_s3fifo import read_trace


def simulate(trace, capacity):
    recency = OrderedDict()  # oldest first
    outcome = []
    for x in trace:
        if x in recency:
            recency.move_to_end(x)
            outcome.append("h")
            continue
        if len(recency) == capacity:
            recency.popitem(last=False)
        recency[x] = None
        outcome.append("m")
    return "".join(outcome)


if __name__ == "__main__":
    print(simulate(read_trace(sys.argv[2]), int(sys.argv[1])))
