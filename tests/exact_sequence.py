"""exact_sequence.py: the C++ caches must agree with the Python references on every single request.

Usage: python3 tests/exact_sequence.py HITRATIO_BINARY {file NAME|zipf ALPHA|scanmix ALPHA}

Replays one trace through both at many capacities and compares the hit/miss sequences. On a
difference it prints the first request that differs and the requests before it.
"file" takes a hand-written trace from tests/traces/. For hand.txt it also checks that every line
of the reference's algorithm ran.
"""
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import ref_lru
import ref_s3fifo

# Each Python reference, and the C++ caches that must match it. The concurrent ones run with 1 shard
# and 1 thread.
S3FIFO_CACHES = ["s3fifo", "s3-mutex", "v2-block", "v3"]
LRU_CACHES = ["lru", "lru-mutex"]
CAPACITIES = [*range(1, 13), 100, 1000]
KEYS, LENGTH = 5_000, 40_000


def lines_that_never_ran(trace, capacity):
    """Runs the reference S3-FIFO and returns which lines of its methods never ran."""
    methods = [m.__code__ for m in vars(ref_s3fifo.S3Fifo).values() if hasattr(m, "__code__")]
    expected = {line for code in methods for _, _, line in code.co_lines()
                if line and line != code.co_firstlineno}
    ran = set()

    def tracer(frame, event, _):
        if frame.f_code in methods:
            ran.add(frame.f_lineno)
            return tracer

    sys.settrace(tracer)
    ref_s3fifo.simulate(trace, capacity)
    sys.settrace(None)
    return expected - ran


def compare(policy, expected_sequences, tool, path, trace, capacities=CAPACITIES):
    output = subprocess.run([tool, "--sequence", policy, path, *map(str, capacities)],
                            check=True, capture_output=True, text=True).stdout.split()
    assert len(output) == len(capacities)
    for capacity, expected, actual in zip(capacities, expected_sequences, output):
        assert len(actual) == len(expected) == len(trace)
        if actual != expected:
            at = next(i for i in range(len(trace)) if actual[i] != expected[i])
            sys.exit(f"{policy}, capacity {capacity}: request {at} (key {trace[at]}) is "
                     f"'{actual[at]}', the reference says '{expected[at]}'.\n"
                     f"Requests up to there: {trace[max(0, at - 40):at + 1]}")


def s3fifo_reference(trace, capacity):
    cache = ref_s3fifo.S3Fifo(capacity)
    sequence = "".join("h" if cache.read(x) else "m" for x in trace)
    assert cache.bound_used == 0, "one thread must never reach evictM's scan bound"
    return sequence


def main():
    tool, kind, argument = sys.argv[1:]
    with tempfile.TemporaryDirectory() as scratch:
        path = ROOT / "tests/traces" / argument
        if kind != "file":
            path = Path(scratch) / "trace.txt"
            subprocess.run([sys.executable, ROOT / "bench/gen_trace.py", kind, "--alpha", argument,
                            "--keys", str(KEYS), "--length", str(LENGTH), "--out", path], check=True)
        trace = ref_s3fifo.read_trace(path)
        if argument == "hand.txt":
            # Capacity 1 as well, for the line that handles a ghost queue without any room.
            missed = lines_that_never_ran(trace, capacity=3) & lines_that_never_ran(trace, capacity=1)
            assert not missed, f"the hand-written trace misses these lines of ref_s3fifo.py: {missed}"
        for reference, caches in [(s3fifo_reference, S3FIFO_CACHES), (ref_lru.simulate, LRU_CACHES)]:
            expected = [reference(trace, capacity) for capacity in CAPACITIES]
            for cache in caches:
                compare(cache, expected, tool, path, trace)
    print(f"{len(trace)} requests x {len(CAPACITIES)} capacities: all caches match")


if __name__ == "__main__":
    main()
