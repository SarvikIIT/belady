"""check_real_traces.py: C++ and Python must agree on the first million requests of a real trace.

Usage: python3 bench/check_real_traces.py HITRATIO_BINARY TRACE.bin

The same check as tests/exact_sequence.py, at the cache sizes that run_real_traces.sh uses. It isn't
part of ctest, because the traces have to be downloaded first.
"""
import sys
import tempfile
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).parent.parent / "tests"))
import exact_sequence as exact

LENGTH = 1_000_000


def main():
    tool, path = sys.argv[1:]
    keys = np.fromfile(path, "<u8", count=LENGTH)
    unique = len(np.unique(keys))
    capacities = [max(1, unique // 1000), unique // 100, unique // 10]
    trace = keys.tolist()
    with tempfile.TemporaryDirectory() as scratch:
        prefix = Path(scratch) / "prefix.bin"
        keys.tofile(prefix)
        for reference, cache in [(exact.s3fifo_reference, "s3fifo"), (exact.ref_lru.simulate, "lru")]:
            expected = [reference(trace, capacity) for capacity in capacities]
            exact.compare(cache, expected, tool, prefix, trace, capacities)
    print(f"{Path(path).stem}: {len(trace)} requests, capacities {capacities}: identical")


if __name__ == "__main__":
    main()
