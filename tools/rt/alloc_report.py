#!/usr/bin/env python3
"""Symbolizes alloc_count.so's report: the allocations of one period on the publishing thread,
grouped by call chain, per period (the samples cover the first periods of the window).
alloc_report.py alloc.txt [frames]"""
import collections
import subprocess
import sys


def symbolize(frames):
    by_file = collections.defaultdict(set)
    for f in frames:
        path, _, off = f.rpartition("+")
        by_file[path].add(off)
    names = {}
    for path, offs in by_file.items():
        offs = sorted(offs)
        if path.startswith("?"):
            names.update({f"{path}+{o}": f"?{o}" for o in offs})
            continue
        out = subprocess.run(["addr2line", "-f", "-C", "-e", path, *offs],
                             capture_output=True, text=True).stdout.split("\n")
        short = path.rsplit("/", 1)[-1]
        for i, o in enumerate(offs):
            fn = out[2 * i] if 2 * i < len(out) else "??"
            names[f"{path}+{o}"] = fn if fn != "??" else f"{short}+{o}"
    return names


def main():
    path = sys.argv[1]
    depth = int(sys.argv[2]) if len(sys.argv) > 2 else 4
    head, samples = [], []
    for line in open(path):
        if line.startswith("S "):
            samples.append(line.split()[1:])
        else:
            head.append(line.rstrip())
    print("\n".join(head))
    if not samples:
        return
    pub = [l for l in head if l.startswith("publishing thread per period")][0].split()
    per_period = float(pub[5]) + float(pub[7]) + float(pub[9])
    periods = len(samples) / per_period
    names = symbolize({f for s in samples for f in s})
    skip = ("alloc_count.so",)
    chains = collections.Counter()
    for s in samples:
        frames = [names[f] for f in s if not any(k in f for k in skip)]
        chains[" <- ".join(frames[:depth])] += 1
    for chain, n in chains.most_common(25):
        print(f"{n / periods:6.2f}  {chain}")


main()
