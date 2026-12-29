#!/usr/bin/env python3
"""Turns a results directory of bench/run.py into report.md and graphs.

  python3 bench/report.py bench/results/<run>

Percentiles, losses and duplicates are computed here from the raw samples every program prints, so
every implementation is summarised by the same code. A value in a table is the median over repeats
of that repeat's statistic, with the range over repeats when there is more than one.
"""

import json
import statistics
import sys
from collections import defaultdict
from pathlib import Path

# The default palette of the dataviz skill, slot order fixed per implementation (never by rank).
COLORS = {
    "rcl": "#257de0",
    "rclcpp_raw": "#f47230",
    "rclcpp": "#00b894",
    "rclpy": "#f2a600",
    "driven_raw": "#ee7fac",
    "driven": "#008a17",
    "events": "#6a4ce2",
    "waitset": "#ec4647",
}
MARKERS = dict(zip(COLORS, "osD^v<>p"))
LABELS = {
    "rcl": "rcl (C, serialized)",
    "rclcpp_raw": "rclcpp serialized",
    "rclcpp": "rclcpp",
    "rclpy": "rclpy",
    "driven_raw": "C-driven, CDR passed",
    "driven": "C-driven",
    "events": "rclemel Events",
    "waitset": "rclemel WaitSet",
    "events_v1": "rclemel Events, V1",
}
NOISY_LOAD = 1.0


def pct(xs, q):
    xs = sorted(xs)
    return xs[min(len(xs) - 1, int(round(q * (len(xs) - 1))))] if xs else None


def human(n):
    for unit, k in (("MiB", 1 << 20), ("KiB", 1 << 10)):
        if n >= k and n % k == 0:
            return f"{n // k} {unit}"
    return f"{n} B"


def summary(values):
    """(median, 'median' or 'median (min-max)') of the per-repeat values; (None, 'n/a') if none."""
    vs = [v for v in values if v is not None]
    if not vs:
        return None, "n/a"
    m = statistics.median(vs)
    fmt = (lambda v: f"{v:.0f}") if abs(m) >= 100 else (lambda v: f"{v:.1f}")
    return m, fmt(m) if len(vs) == 1 else f"{fmt(m)} ({fmt(min(vs))}-{fmt(max(vs))})"


def stats_us(samples_ns):
    us = [s / 1000 for s in samples_ns]
    return {"p50": pct(us, 0.5), "p99": pct(us, 0.99), "max": max(us) if us else None}


def one_way_samples(result, warmup, count):
    """Latencies of the first arrival of each expected sequence number, lost and duplicate counts."""
    seen, lat = set(), []
    for seq, ns in zip(result.get("seq", []), result.get("lat_ns", [])):
        if warmup <= seq < warmup + count and seq not in seen:
            seen.add(seq)
            lat.append(ns)
    return lat, count - len(seen), len(result.get("seq", [])) - len(seen)


def cpu_pct(r):
    if not r or not r.get("wall_ns") and not r.get("last_ns"):
        return None
    wall = r.get("wall_ns") or (r["last_ns"] - r["first_ns"])
    return 100 * r["cpu_ns"] / wall if wall > 0 else None


def table(title, unit, rows, impls, sizes, note=""):
    out = [f"### {title}", ""]
    if note:
        out += [note, ""]
    out.append("| size | " + " | ".join(LABELS.get(i, i) for i in impls) + " |")
    out.append("|---" * (len(impls) + 1) + "|")
    for s in sizes:
        out.append(f"| {human(s)} | " + " | ".join(rows.get((i, s), "n/a") for i in impls) + " |")
    out += ["", f"Unit: {unit}.", ""]
    return out


def cell_errors(c, settings):
    """What went wrong in a cell, as short phrases; empty when nothing did."""
    errs = []
    r = c.get("result")
    if c.get("error"):
        errs.append("harness: " + c["error"].strip().splitlines()[-1])
    if r is None:
        errs.append("no result")
        r = {}
    if r.get("error"):
        errs.append(r["error"])
    for name, code in (c.get("exit") or {}).items():
        if code not in (0, None):
            errs.append(f"{name} exit {code}")
    if c.get("hung"):
        errs.append(f"killed after SIGINT: {c['hung']}")
    for k in ("bad", "dup", "undecodable", "refused"):
        if r.get(k):
            errs.append(f"{k} {r[k]}")
    pub = c.get("pub_result") or {}
    if pub.get("failed"):
        errs.append(f"publish failed {pub['failed']}")
    if c["scenario"] in ("oneway", "throughput", "suspend_1khz", "suspend_flood") and r:
        count = settings["count"] if c["scenario"] in ("oneway", "suspend_1khz") else settings["flood_count"]
        _, _, dup = one_way_samples(r, settings["warmup"], count)
        if dup:
            errs.append(f"duplicates {dup}")
    errs += c.get("alloc_errors") or []
    if c["scenario"] == "stages":
        iters = c.get("iters") or 0
        for side in ("rclcpp", "emela"):
            taken = (r.get(f"{side}_sink") or {}).get("taken") or 0
            if 0 < taken < iters // 2:
                errs.append(f"{side}: the sink took {taken} of {iters}, so some timed publishes may have had no reader")
            if (r.get(side) or {}).get("error"):
                errs.append(f"{side}: {r[side]['error']}")
    if c["scenario"] in ("pubcall_shm", "pubcall_udp") and r.get("failed"):
        errs.append(f"rcl refused {r['failed']} calls")
    if c["scenario"] == "stages":
        for side in ("rclcpp", "emela"):
            if not r.get(side):
                errs.append(f"{side} printed nothing")
            elif r[side].get("failed"):
                errs.append(f"{side} failed {r[side]['failed']}")
            if not (r.get(f"{side}_sink") or {}).get("taken"):
                errs.append(f"{side}: the sink took nothing, so publish may not have reached DDS")
    if c["scenario"] == "micro" and r and r.get("port_calls") != len(r.get("batch_ns", [])) * r.get("batch", 0):
        errs.append(f"port saw {r.get('port_calls')} of {len(r.get('batch_ns', [])) * r.get('batch', 0)} publishes")
    return errs


def main():
    run = Path(sys.argv[1])
    cells = [json.loads(l) for l in (run / "cells.jsonl").read_text().splitlines() if l.strip()]
    cond = json.loads((run / "conditions.json").read_text())
    settings = cond["settings"]
    if not cells:
        sys.exit(f"{run}: no cells")
    loads = [c["loadavg_before"][0] for c in cells]
    noisy = cond["profile"] != "full" or max(loads) > NOISY_LOAD

    by = defaultdict(list)
    errors = []
    for c in cells:
        by[(c["scenario"], c["impl"], c["size"])].append(c)
        errs = cell_errors(c, settings)
        if errs:
            errors.append(f"{c['scenario']} {c['impl']} {human(c['size'])} repeat {c['repeat']}: " + "; ".join(errs))

    md = ["# rclemel benchmark report", ""]
    if noisy:
        md += [
            f"> **PRELIMINARY, NOISY.** Profile `{cond['profile']}`, 1-minute load average {min(loads):.1f} "
            f"to {max(loads):.1f} before the cells, on {cond['nproc']} logical CPUs. These numbers show "
            "that the harness works. They are not results: rerun `bench/run.sh full` on a quiet "
            "machine before quoting any of them.",
            "",
        ]
    md += ["## Errors", ""]
    md += [f"- {e}" for e in errors] if errors else [
        "None: every cell printed a result, every process exited 0, and no message was bad, duplicated "
        "or refused."]
    md += [""]

    series = {}  # (metric, impl) -> [(size, value)] for graphs

    def sizes_of(scenario):
        return sorted({c["size"] for c in cells if c["scenario"] == scenario})

    def impls_of(scenario, order):
        return [i for i in order if any(c["impl"] == i for c in cells if c["scenario"] == scenario)]

    def latency_tables(scenario, impls, per_cell, title, note, expected):
        """per_cell(cell) -> (samples_ns, lost) or None."""
        rows = {"p50": {}, "p99": {}, "max": {}, "lost": {}}
        for impl in impls:
            for s in sizes_of(scenario):
                st = [x for x in (per_cell(c) for c in by.get((scenario, impl, s), [])) if x]
                for k in ("p50", "p99", "max"):
                    m, rows[k][(impl, s)] = summary([stats_us(x[0])[k] for x in st])
                    if m is not None and k in ("p50", "p99"):
                        series.setdefault((f"{scenario}_{k}", impl), []).append((s, m))
                _, rows["lost"][(impl, s)] = summary([x[1] for x in st])
        out = []
        for k in ("p50", "p99", "max"):
            out += table(f"{title}: {k}", "microseconds", rows[k], impls, sizes_of(scenario), note if k == "p50" else "")
        out += table(f"{title}: lost", f"messages of {expected}", rows["lost"], impls, sizes_of(scenario))
        return out

    def one_way_cell(expected):
        def f(c):
            if not c.get("result"):
                return None
            lat, lost, _ = one_way_samples(c["result"], settings["warmup"], expected)
            return lat, lost
        return f

    rtt_impls = impls_of("rtt", COLORS)
    if rtt_impls:
        md += ["## Round trip through an echo node", ""]
        md += latency_tables(
            "rtt", rtt_impls,
            lambda c: (c["result"]["rtt_ns"], settings["count"] - len(c["result"]["rtt_ns"])) if c.get("result") and "rtt_ns" in c["result"] else None,
            "Round trip",
            f"rclcpp `bench ping` sends {settings['count']} stamped messages at {settings['rate']} Hz "
            f"(after {settings['warmup']} for warmup) and times each echo. Only the echo node differs "
            "between columns.",
            settings["count"],
        )
        cpu, rss = {}, {}
        for impl in rtt_impls:
            for s in sizes_of("rtt"):
                us = [c["dut"] for c in by.get(("rtt", impl, s), []) if c.get("dut")]
                m, cpu[(impl, s)] = summary([u["cpu_pct"] for u in us])
                if m is not None:
                    series.setdefault(("rtt_cpu", impl), []).append((s, m))
                _, rss[(impl, s)] = summary([u["rss_kb"] / 1024 for u in us if u.get("rss_kb")])
        md += table("CPU of the echo node", "percent of one core while ping sends", cpu, rtt_impls, sizes_of("rtt"))
        md += table("Memory of the echo node", "MiB resident (VmRSS) when ping has sent", rss, rtt_impls, sizes_of("rtt"))

    way_impls = impls_of("oneway", ONE_WAY_ORDER)
    if way_impls:
        md += ["## One way, publisher to subscriber of the same implementation", ""]
        md += latency_tables(
            "oneway", way_impls, one_way_cell(settings["count"]), "One way",
            "Latency is the subscriber's time after `take` or the callback got the decoded message, "
            "minus the stamp the publisher wrote before encoding. Both processes stamp with "
            "CLOCK_MONOTONIC on one machine. Each sequence number counts once.",
            settings["count"],
        )
        md += cpu_table("oneway", way_impls, by, sizes_of("oneway"))

    flood_impls = impls_of("throughput", ONE_WAY_ORDER)
    if flood_impls:
        rate, mbs, lost, sent = {}, {}, {}, {}
        for impl in flood_impls:
            for s in sizes_of("throughput"):
                rs, ls, ps = [], [], []
                for c in by.get(("throughput", impl, s), []):
                    r, p = c.get("result") or {}, c.get("pub_result") or {}
                    if r.get("got", 0) > 1 and r["last_ns"] > r["first_ns"]:
                        rs.append((r["got"] - 1) / ((r["last_ns"] - r["first_ns"]) / 1e9))
                    if r:
                        ls.append(one_way_samples(r, settings["warmup"], settings["flood_count"])[1])
                    if p.get("wall_ns"):
                        ps.append(p["sent"] / (p["wall_ns"] / 1e9))
                m, rate[(impl, s)] = summary(rs)
                mm, mbs[(impl, s)] = summary([x * s / (1 << 20) for x in rs])
                if mm is not None:
                    series.setdefault(("throughput_mibs", impl), []).append((s, mm))
                _, lost[(impl, s)] = summary(ls)
                _, sent[(impl, s)] = summary(ps)
        md += ["## Throughput, publisher back to back", "",
               f"The publisher sends {settings['flood_count']} messages with no pause. The received rate is "
               "the subscriber's count over the time from its first to its last receive. Reliable keep_last 16 "
               "lets a slow subscriber lose messages, so read the rate together with the losses.", ""]
        sizes = sizes_of("throughput")
        md += table("Sent rate", "messages per second, publisher's own clock", sent, flood_impls, sizes)
        md += table("Received rate", "messages per second", rate, flood_impls, sizes)
        md += table("Received bandwidth", "MiB of data per second", mbs, flood_impls, sizes)
        md += table("Lost", f"messages of {settings['flood_count']}", lost, flood_impls, sizes)
        md += cpu_table("throughput", flood_impls, by, sizes)

    md += stages_section(cells, by)
    md += ladder_section(cells, series, rtt_impls)
    md += suspend_section(cells, by, settings)
    md += ["## Conditions", "", "```json", json.dumps(cond, indent=2), "```", ""]
    md += ["## Graphs", ""]
    for name in graphs(run, series, noisy, loads):
        md.append(f"![{name}]({name})")
    (run / "report.md").write_text("\n".join(md) + "\n")
    print(run / "report.md")


ONE_WAY_ORDER = ["rclcpp", "rclpy", "events", "waitset"]


def cpu_table(scenario, impls, by, sizes):
    cpu = {}
    for impl in impls:
        for s in sizes:
            cs = by.get((scenario, impl, s), [])
            p = summary([cpu_pct(c.get("pub_result")) for c in cs])[1]
            q = summary([cpu_pct(c.get("result")) for c in cs])[1]
            cpu[(impl, s)] = f"{p} / {q}"
    return table("CPU, publisher / subscriber", "percent of one core: the publisher's from its first to its "
                 "last measured send, the subscriber's from its first to its last measured receive, each "
                 "from CLOCK_PROCESS_CPUTIME_ID", cpu, impls, sizes)


def stages_section(cells, by):
    stages = [c for c in cells if c["scenario"] == "stages"]
    if not stages:
        return []
    out = ["## Where the time goes", "",
           "Publish path, one message, nanoseconds, a subscriber matched in another process; each side "
           "takes the median of five interleaved rounds. `rmw` is rmw_publish_serialized_message, `rcl` is "
           "rcl_publish_serialized_message minus rmw, `Emela encode` and `decode` are `Message.encode` and "
           "`decode` in a loop, and the boundary is Emela's `publish` minus its encode minus rcl's publish. "
           "The boundary subtracts numbers measured in different processes, so it is inferred.", "",
           "| size | rclcpp serialize | rclcpp publish | rmw (DDS write) | rcl | Emela encode | Emela publish | boundary (inferred) |",
           "|---|---|---|---|---|---|---|---|"]
    for s in sorted({c["size"] for c in stages}):
        vals = defaultdict(list)
        for c in by[("stages", "both", s)]:
            r = c.get("result") or {}
            cp, em = r.get("rclcpp") or {}, r.get("emela") or {}
            rcl = cp.get("rcl_publish_ns")
            for k, v in (
                ("ser", cp.get("serialize_ns")), ("pub", cp.get("publish_ns")), ("rmw", cp.get("rmw_publish_ns")),
                ("rcl", rcl - cp["rmw_publish_ns"] if rcl is not None and "rmw_publish_ns" in cp else None),
                ("enc", em.get("encode_ns")), ("epub", em.get("publish_ns")),
                ("bnd", em["publish_ns"] - em["encode_ns"] - rcl if "publish_ns" in em and rcl is not None else None),
            ):
                vals[k].append(v)
        out.append(f"| {human(s)} | " + " | ".join(summary(vals[k])[1] for k in
                   ("ser", "pub", "rmw", "rcl", "enc", "epub", "bnd")) + " |")
    out.append("")
    return out


def ladder_section(cells, series, rtt_impls):
    if not rtt_impls:
        return []
    sizes = sorted({c["size"] for c in cells if c["scenario"] == "rtt"})
    p50 = {(i, s): v for (m, i), pts in series.items() if m == "rtt_p50" for s, v in pts}
    out = ["## The echo ladder", "",
           "Each echo node adds one layer to the one it is compared with, so the difference of the round-trip "
           "p50 (medians over repeats) is that layer's cost, inferred. A difference inside the repeats' "
           "range is no measurable difference.", "",
           "| step | adds | " + " | ".join(human(s) for s in sizes) + " |", "|---|---|" + "---|" * len(sizes)]
    steps = [("rclcpp_raw", "rcl", "rclcpp executor"), ("rclcpp", "rclcpp_raw", "rclcpp deserialize + serialize"),
             ("driven_raw", "rcl", "C-driven: one Emela launch, reply parsing, copies"),
             ("driven", "driven_raw", "Emela decode + encode"),
             ("events", "driven", "Emela scheduler and rmw callback wake"),
             ("waitset", "events", "wait-set thread instead of rmw callbacks")]
    for a, b, what in steps:
        if a in rtt_impls and b in rtt_impls:
            row = [f"{p50[(a, s)] - p50[(b, s)]:+.1f} us" if (a, s) in p50 and (b, s) in p50 else "n/a" for s in sizes]
            out.append(f"| {LABELS[a]} - {LABELS[b]} | {what} | " + " | ".join(row) + " |")
    out.append("")
    return out


def suspend_section(cells, by, settings):
    """#48: the four measurements of docs/design/decision-suspend-publish.md."""
    have = {c["scenario"] for c in cells}
    if not have & {"pubcall_shm", "pubcall_udp", "stall", "micro", "suspend_1khz", "suspend_flood", "fifo"}:
        return []
    out = ["## #48: sender-side waiting and the cost of a `suspend fn publish`", "",
           "The measurements of docs/design/decision-suspend-publish.md (\"What #17 must measure to decide "
           "(c)\"). They give the numbers its reading rules need and decide nothing by themselves.", ""]
    pc = [(sc, c) for sc in ("pubcall_shm", "pubcall_udp", "stall") for c in cells if c["scenario"] == sc]
    if pc:
        out += ["### 1 and 2: time of each rcl_publish_serialized_message", "",
                "`pubcall_shm` and `pubcall_udp` publish at 1 kHz with KEEP_LAST 10 to a matched subscriber, "
                "over the default shared memory and over UDPv4 only with localhost discovery. `stall` uses "
                "KEEP_ALL with max_samples 16 on both sides (bench/stall_profile.xml) and a reader that never "
                "takes, at 100 Hz. Failed calls are the ones rcl refused.", "",
                "| cell | size | median us | p99 us | max us | calls | failed | first error |",
                "|---|---|---|---|---|---|---|---|"]
        for sc in ("pubcall_shm", "pubcall_udp", "stall"):
            for s in sorted({c["size"] for _, c in pc if _ == sc}):
                runs = [c.get("result") or {} for c in by.get((sc, "rcl", s), [])]
                calls = [r["call_ns"] for r in runs if r.get("call_ns")]
                errs = sorted({r.get("first_error") or r.get("error") or "" for r in runs} - {""})
                out.append(
                    f"| {sc} | {human(s)} | {summary([pct(x, .5) / 1000 for x in calls])[1]} | "
                    f"{summary([pct(x, .99) / 1000 for x in calls])[1]} | {summary([max(x) / 1000 for x in calls])[1]} | "
                    f"{summary([len(x) for x in calls])[1]} | {summary([r.get('failed') for r in runs])[1]} | "
                    f"{'; '.join(errs)[:120] or '-'} |")
        out.append("")
        for c in by.get(("stall", "rcl", 100), []):
            r = c.get("result") or {}
            calls = r.get("call_ns") or []
            slow = sum(1 for x in calls if x >= 90_000_000)
            slow_failed = sum(1 for x in r.get("failed_ns") or [] if x >= 90_000_000)
            if not calls:
                verdict = f"no measurement ({r.get('error') or 'no result'})"
            elif slow_failed or slow:
                verdict = "reproduced"
            else:
                verdict = ("not reproduced: no call took 90 ms or more, so the profile did not take effect "
                           "or the reader acknowledged anyway")
            failed = r.get("failed", 0)
            out.append(f"Stall, repeat {c['repeat']}: {verdict} ({slow} calls of 90 ms or more, {slow_failed} of "
                       f"them refused, {failed} refused in all).")
        out.append("")
    micro = [c for c in cells if c["scenario"] == "micro"]
    if micro:
        out += ["### 3a: micro, ns per publish through null ports, one pinned core", "",
                "V0 `fn` all the way down, V1 both operations `suspend fn` resumed on the spot, V2 V0 plus a "
                "pass-through port layer, V3 V0 plus one background task per message, timed until the port "
                "has seen every publish of the batch. Batches of 10,000 publishes of 16 B. Median and p99 are "
                "over a run's batches, then the median over runs (range over runs). Emela objects per publish come "
                "from the -DEMELA_ALLOC_STATS build: all batches minus one batch, over the publishes between. "
                "Runtime structures allocated with plain malloc (fibers, sleepers) are not counted, and V3's "
                "count includes its polling `sleep(0)` while it waits for its tasks.", "",
                "| variant | median ns | p99 ns | Emela objects allocated per publish | max RSS MiB | median vs V0 |",
                "|---|---|---|---|---|---|"]
        med = {}
        for v in ("v0", "v1", "v2", "v3"):
            runs = [c["result"] for c in micro if c["impl"] == v and c.get("result")]
            per = [[t / r["batch"] for t in r["batch_ns"]] for r in runs]
            m, mt = summary([statistics.median(x) for x in per])
            _, pt = summary([pct(x, 0.99) for x in per])
            apps = [c.get("allocs_per_publish") for c in micro if c["impl"] == v and c.get("allocs_per_publish") is not None]
            nt = "n/a" if not apps else f"{statistics.median(apps):.3f}" + (
                f" ({min(apps):.3f}-{max(apps):.3f})" if len(apps) > 1 else "")
            _, rt = summary([c["maxrss_kb"] / 1024 for c in micro if c["impl"] == v and c.get("maxrss_kb")])
            med[v] = m
            ratio = f"{100 * (m / med['v0'] - 1):+.0f} %" if m is not None and med.get("v0") else "n/a"
            out.append(f"| {v.upper()} | {mt} | {pt} | {nt} | {rt} | {ratio} |")
        out.append("")
    for scenario, title in (("suspend_1khz", "1 kHz"), ("suspend_flood", "back to back")):
        cs = [c for c in cells if c["scenario"] == scenario]
        if not cs:
            continue
        expected = settings["count"] if scenario == "suspend_1khz" else settings["flood_count"]
        out += [f"### 3b: end to end, Events talker and listener, {title}", "",
                "V0 calls `publish`. V1 calls it through `Send`, one `suspend fn` resumed on the spot over the "
                "real publisher; the doc's V1 also makes the port's `publish` suspend, which the library "
                "cannot do without changing `Port`, so this V1 has one suspending layer, not two. Publisher on "
                "CPU 2, subscriber on CPU 4. Back to back, latency mostly measures the subscriber's queue, so "
                "the sent rate and the publisher's CPU per message are the numbers to read there.", "",
                "| size | variant | p50 us | p99 us | max us | lost | sent msg/s | publisher CPU us/msg | p50 vs V0 |",
                "|---|---|---|---|---|---|---|---|---|"]
        for size in sorted({c["size"] for c in cs}):
            base = None
            for impl, label in (("events", "V0"), ("events_v1", "V1")):
                runs = by.get((scenario, impl, size), [])
                st = [one_way_samples(c["result"], settings["warmup"], expected) for c in runs if c.get("result")]
                lat = [stats_us(x[0]) for x in st]
                m50, t50 = summary([x["p50"] for x in lat])
                pubs = [c.get("pub_result") or {} for c in runs]
                sent = summary([p["sent"] / (p["wall_ns"] / 1e9) for p in pubs if p.get("wall_ns")])[1]
                per = summary([p["cpu_ns"] / p["sent"] / 1000 for p in pubs if p.get("sent")])[1]
                base = m50 if impl == "events" else base
                ratio = f"{100 * (m50 / base - 1):+.0f} %" if impl != "events" and m50 and base else ""
                out.append(f"| {human(size)} | {label} | {t50} | {summary([x['p99'] for x in lat])[1]} | "
                           f"{summary([x['max'] for x in lat])[1]} | {summary([x[1] for x in st])[1]} | {sent} | {per} | {ratio} |")
        out.append("")
    fifo = [c.get("result") for c in cells if c["scenario"] == "fifo" and c.get("result")]
    if fifo:
        bad = sum(r["out_of_order"] for r in fifo)
        rounds = sum(r["rounds"] for r in fifo)
        out += ["### 4: wake order of equal sleeps on the real runtime", "",
                f"{len(fifo)} run(s) of rounds of {fifo[0]['tasks']} tasks that each sleep 5 ms from the same "
                f"turn: {bad} of {rounds} rounds woke in a different order than they started.", ""]
    return out


def graphs(run, series, noisy, loads):
    try:
        import matplotlib

        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
    except ImportError:
        print("matplotlib is missing: no graphs (bench/run.sh installs it in bench/.venv)", file=sys.stderr)
        return []
    made = []
    for metric, ylabel, title in (
        ("rtt_p50", "round trip p50 (us)", "Round trip through an echo node, p50"),
        ("rtt_p99", "round trip p99 (us)", "Round trip through an echo node, p99"),
        ("oneway_p50", "one-way p50 (us)", "Publisher to subscriber, p50"),
        ("throughput_mibs", "received MiB/s", "Throughput, publisher back to back"),
        ("rtt_cpu", "CPU of the echo node (% of one core)", "CPU of the echo node at the ping rate"),
    ):
        lines = {i: sorted(pts) for (m, i), pts in series.items() if m == metric}
        if not lines:
            continue
        fig, ax = plt.subplots(figsize=(8, 5), dpi=120)
        for impl in COLORS:
            if impl not in lines:
                continue
            xs, ys = zip(*lines[impl])
            ax.plot(xs, ys, color=COLORS[impl], marker=MARKERS[impl], markersize=6, linewidth=2, label=LABELS[impl])
        ax.set_xscale("log", base=2)
        if metric != "rtt_cpu":
            ax.set_yscale("log")
        ax.set_xlabel("data size (bytes)")
        ax.set_ylabel(ylabel)
        ax.set_title(title + ("  [PRELIMINARY, NOISY]" if noisy else ""), fontsize=11)
        ax.grid(True, which="major", color="#e5e5e5", linewidth=0.8)
        for side in ("top", "right"):
            ax.spines[side].set_visible(False)
        ax.legend(frameon=False, fontsize=8)
        if noisy:
            fig.text(0.01, 0.01, f"load average {min(loads):.1f}-{max(loads):.1f} before the cells; not a result",
                     fontsize=7, color="#9c9c9c")
        fig.tight_layout()
        name = f"{metric}.png"
        fig.savefig(run / name)
        plt.close(fig)
        made.append(name)
    return made


if __name__ == "__main__":
    main()
