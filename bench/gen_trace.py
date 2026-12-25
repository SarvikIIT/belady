"""gen_trace.py: writes a synthetic trace.

Usage: python3 bench/gen_trace.py {zipf|scanmix} --alpha A --keys N --length L [--seed S] --out FILE

zipf:     key i (from 0) is requested with probability proportional to 1 / (i + 1)^alpha.
scanmix:  the same, interrupted after every 5% of the trace by a sequential scan over keys that
          are never used again. Each scan is keys/10 long. A scan is what LRU handles worst: it
          pushes out everything useful to make room for keys that never come back.

A FILE that ends in .bin gets raw 64-bit integers, for bench/harness.cpp. Any other file gets text,
one key per line.

The same arguments always give the same trace, so traces are generated when needed and not committed.
"""
import argparse

import numpy as np


def zipf(alpha, keys, length, rng):
    cumulative = np.cumsum(1.0 / np.arange(1, keys + 1) ** alpha)
    return np.searchsorted(cumulative, rng.random(length) * cumulative[-1], side="right")


def with_scans(trace, keys):
    scan_length = keys // 10
    next_new_key = keys  # above every Zipf key, so scan keys are used once only
    pieces = []
    for piece in np.array_split(trace, 20):
        pieces += [piece, np.arange(next_new_key, next_new_key + scan_length)]
        next_new_key += scan_length
    return np.concatenate(pieces)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("kind", choices=["zipf", "scanmix"])
    parser.add_argument("--alpha", type=float, default=0.99)
    parser.add_argument("--keys", type=int, required=True)
    parser.add_argument("--length", type=int, required=True, help="requests, not counting scans")
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--out", required=True)
    args = parser.parse_args()

    trace = zipf(args.alpha, args.keys, args.length, np.random.default_rng(args.seed))
    if args.kind == "scanmix":
        trace = with_scans(trace, args.keys)
    if args.out.endswith(".bin"):
        trace.astype(np.uint64).tofile(args.out)
        return
    with open(args.out, "w") as out:
        out.write("\n".join(map(str, trace.tolist())) + "\n")


if __name__ == "__main__":
    main()
