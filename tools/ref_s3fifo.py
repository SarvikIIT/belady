"""ref_s3fifo.py: the reference S3-FIFO that the C++ versions must match, request by request.

A line-by-line transcription of Algorithm 1 in Yang et al., "FIFO queues are all you need for
cache eviction" (SOSP 2023). The numbered comments quote the pseudocode. Where the pseudocode
leaves something open, the choice is marked "Choice:" and explained in docs/decisions.md.

Usage: python3 tools/ref_s3fifo.py CAPACITY TRACE     prints one h (hit) or m (miss) per request
"""
import sys
from collections import deque


class S3Fifo:
    def __init__(self, capacity):
        self.C = capacity
        self.S, self.M, self.G = deque(), deque(), deque()  # left end = head, right end = tail
        self.in_G = set()  # the same keys as G, for fast lookup
        self.freq = {}     # one entry per cached key, so "x in S or x in M" is "x in freq"
        self.bound_used = 0  # how often evictM's scan bound mattered; must stay 0 (see evictM)

    def read(self, x):                                      #  1: function READ(x)
        if x in self.freq:                                  #  2:   if x in S or x in M then
            self.freq[x] = min(self.freq[x] + 1, 3)         #  3:     x.freq <- min(x.freq + 1, 3)
            return True
        #                                                      4:   else
        self.insert(x)                                      #  5:     INSERT(x)
        self.freq[x] = 0                                    #  6:     x.freq <- 0
        return False

    def insert(self, x):                                    #  7: function INSERT(x)
        while len(self.S) + len(self.M) >= self.C:          #  8:   while cache is full do
            self.evict()                                    #  9:     EVICT()
        if x in self.in_G:                                  # 10:   if x in G then
            self.M.appendleft(x)                            # 11:     insert x to head of M
        else:                                               # 12:   else
            self.S.appendleft(x)                            # 13:     insert x to head of S

    def evict(self):                                        # 14: function EVICT
        if 10 * len(self.S) >= self.C:                      # 15:   if S.size >= 0.1 * cache size then
            self.evictS()                                   # 16:     EVICTS()
        else:                                               # 17:   else
            self.evictM()                                   # 18:     EVICTM()

    def evictS(self):                                       # 19: function EVICTS
        evicted = False                                     # 20:   evicted <- false
        while not evicted and len(self.S) > 0:              # 21:   while not evicted and S.size > 0 do
            t = self.S[-1]                                  # 22:     t <- tail of S
            if self.freq[t] > 1:                            # 23:     if t.freq > 1 then
                self.M.appendleft(t)                        # 24:       insert t to M
                # Choice: "full" means M has reached its 90% share.
                if 10 * len(self.M) >= 9 * self.C:          # 25:       if M is full then
                    self.evictM()                           # 26:         EVICTM()
            else:                                           # 27:     else
                self.insert_ghost(t)                        # 28:       insert t to G
                del self.freq[t]
                evicted = True                              # 29:       evicted <- true
            self.S.pop()                                    # 30:     remove t from S

    def evictM(self):                                       # 31: function EVICTM
        evicted = False                                     # 32:   evicted <- false
        # Choice: at most 3|M| reinsertions. One thread can't reach that, because each freq is at
        # most 3. It matters in the concurrent cache, where readers raise freq during the scan.
        reinsertions_left = 3 * len(self.M)
        while not evicted and len(self.M) > 0:              # 33:   while not evicted and M.size > 0 do
            t = self.M.pop()                                # 34:     t <- tail of M
            if self.freq[t] > 0 and reinsertions_left > 0:  # 35:     if t.freq > 0 then
                self.M.appendleft(t)                        # 36:       insert t to head of M
                self.freq[t] -= 1                           # 37:       t.freq <- t.freq - 1
                reinsertions_left -= 1
            else:                                           # 38:     else
                self.bound_used += self.freq[t] > 0
                del self.freq[t]                            # 39:       remove t from M
                evicted = True                              # 40:       evicted <- true

    def insert_ghost(self, t):
        """The paper: G holds as many keys as M, and "when G is full, it evicts objects in FIFO order"."""
        limit = 9 * self.C // 10  # Choice: rounded down, so a cache of 1 remembers nothing
        if limit == 0:
            return
        if len(self.G) == limit:
            self.in_G.remove(self.G.pop())
        self.G.appendleft(t)
        self.in_G.add(t)


def simulate(trace, capacity):
    cache = S3Fifo(capacity)
    return "".join("h" if cache.read(x) else "m" for x in trace)


def read_trace(path):
    """One key per line. '#' starts a comment."""
    with open(path) as lines:
        keys = (line.split("#")[0].strip() for line in lines)
        return [int(key) for key in keys if key]


if __name__ == "__main__":
    print(simulate(read_trace(sys.argv[2]), int(sys.argv[1])))
