#!/usr/bin/env python3
"""Summarizes rt_probe rows (due, ran, publish returned; ns). analyze.py label file... prints one
line per file: wake latency (ran - due) and response (publish returned - due), in microseconds, and
the periods skipped. The first 500 ticks are warmup and left out."""
import sys

import numpy as np

WARMUP = 500
PERIOD_NS = 2_000_000


def summary(path):
    rows = np.loadtxt(path, dtype=np.int64, ndmin=2)[WARMUP:]
    due, ran, done = rows[:, 0], rows[:, 1], rows[:, 2]
    wake = (ran - due) / 1000.0
    resp = (done - due) / 1000.0
    skipped = int(np.sum(np.diff(due) // PERIOD_NS - 1))
    q = lambda a: [np.percentile(a, p) for p in (50, 99, 99.9)] + [a.max()]
    return len(rows), q(wake), q(resp), skipped


def main():
    label = sys.argv[1]
    for path in sys.argv[2:]:
        n, wake, resp, skipped = summary(path)
        fmt = lambda v: " ".join(f"{x:8.1f}" for x in v)
        print(f"{label:14s} n={n:5d} wake p50/p99/p99.9/max {fmt(wake)}  resp {fmt(resp)}  skipped {skipped}  {path}")


main()
