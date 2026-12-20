#!/usr/bin/env python3
"""Rolls up the jitter matrix: for each variant, the median over repetitions of each percentile of
wake latency and response (us), with the range over repetitions. matrix.py DIR (rows_<v>_<rep>.txt)"""
import collections
import glob
import os
import sys

import numpy as np

WARMUP = 500
PCTS = (50, 99, 99.9, 100)


def main():
    runs = collections.defaultdict(list)
    for path in sorted(glob.glob(os.path.join(sys.argv[1], "rows_*_[0-9]*.txt"))):
        variant = os.path.basename(path).split("_")[1]
        rows = np.loadtxt(path, dtype=np.int64, ndmin=2)[WARMUP:]
        wake = (rows[:, 1] - rows[:, 0]) / 1000.0
        resp = (rows[:, 2] - rows[:, 0]) / 1000.0
        runs[variant].append([np.percentile(wake, p) for p in PCTS] + [np.percentile(resp, p) for p in PCTS])
    print("| variant | reps | wake p50 | wake p99 | wake p99.9 | wake max | resp p50 | resp p99 | resp p99.9 | resp max |")
    print("|---|---|---|---|---|---|---|---|---|---|")
    for variant, rs in runs.items():
        a = np.array(rs)
        cells = [f"{np.median(a[:, i]):.0f} ({a[:, i].min():.0f}-{a[:, i].max():.0f})" for i in range(a.shape[1])]
        print(f"| {variant} | {len(rs)} | " + " | ".join(cells) + " |")


main()
