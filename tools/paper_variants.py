"""paper_variants.py: does it matter that the S3-FIFO paper's text and its pseudocode disagree?

The text (sections 4.1 and 4.2) says two things that Algorithm 1 does not do:
  clear_freq:    an entry's freq is reset to 0 when it moves from S to M
  forget_ghost:  a key is removed from G when it is requested again
We follow Algorithm 1. This measures the hit ratio of all four combinations, so that
docs/decisions.md can say what the choice costs.

Usage: python3 tools/paper_variants.py TRACE...     writes CSV to stdout
"""
import sys
from multiprocessing import Pool
from pathlib import Path

from ref_s3fifo import S3Fifo, read_trace

CAPACITIES = [100, 1_000, 10_000]


class ClearFreq(S3Fifo):
    def evictS(self):
        # Same loop as the reference, except for the marked line.
        evicted = False
        while not evicted and len(self.S) > 0:
            t = self.S[-1]
            if self.freq[t] > 1:
                self.freq[t] = 0  # <- the difference
                self.M.appendleft(t)
                if 10 * len(self.M) >= 9 * self.C:
                    self.evictM()
            else:
                self.insert_ghost(t)
                del self.freq[t]
                evicted = True
            self.S.pop()


class ForgetGhost(S3Fifo):
    def insert(self, x):
        super().insert(x)
        if x in self.in_G:
            self.in_G.remove(x)
            self.G.remove(x)


class Both(ForgetGhost, ClearFreq):
    pass


VARIANTS = {"pseudocode": S3Fifo, "clear_freq": ClearFreq, "forget_ghost": ForgetGhost, "both": Both}


def measure(job):
    path, capacity, variant = job
    trace = read_trace(path)
    cache = VARIANTS[variant](capacity)
    hits = sum(cache.read(x) for x in trace)
    return f"{Path(path).stem},{capacity},{variant},{len(trace)},{hits},{hits / len(trace):.6f}"


if __name__ == "__main__":
    jobs = [(path, c, v) for path in sys.argv[1:] for c in CAPACITIES for v in VARIANTS]
    print("trace,capacity,variant,requests,hits,hit_ratio")
    with Pool(12) as pool:
        for row in pool.imap(measure, jobs):
            print(row)
