#!/usr/bin/env python3
"""Turns a results directory of bench/run.py into report.md and graphs.

  python3 bench/report.py bench/results/<run>

Percentiles are computed here, from the raw samples every program prints, so every implementation
is summarised by the same code. A value in a table is the median over repeats of that repeat's
statistic, with the range over repeats when there is more than one.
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
    """'median' or 'median (min-max)' of the per-repeat values, None when there are none."""
    vs = [v for v in values if v is not None]
    if not vs:
        return None, "n/a"
    m = statistics.median(vs)
    fmt = (lambda v: f"{v:.0f}") if m >= 100 else (lambda v: f"{v:.1f}")
    return m, fmt(m) if len(vs) == 1 else f"{fmt(m)} ({fmt(min(vs))}-{fmt(max(vs))})"


def latency_stats(samples_ns, expected):
    us = [s / 1000 for s in samples_ns]
    return {
        "n": len(us),
        "lost": expected - len(us),
        "p50": pct(us, 0.5),
        "p99": pct(us, 0.99),
        "max": max(us) if us else None,
    }


def load(run):
    cells = [json.loads(l) for l in (run / "cells.jsonl").read_text().splitlines() if l.strip()]
    cond = json.loads((run / "conditions.json").read_text())
    return cells, cond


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


def main():
    run = Path(sys.argv[1])
    cells, cond = load(run)
    settings = cond["settings"]
    loads = [c["loadavg_before"][0] for c in cells] + [c["loadavg_after"][0] for c in cells]
    noisy = cond["profile"] != "full" or max(loads) > NOISY_LOAD
    errors = []

    by = defaultdict(list)
    for c in cells:
        by[(c["scenario"], c["impl"], c["size"])].append(c)
        if c["result"] is None or c.get("hung") or c["result"].get("error"):
            errors.append(f"{c['scenario']} {c['impl']} {human(c['size'])} repeat {c['repeat']}: "
                          f"result {'missing' if c['result'] is None else c['result'].get('error', 'ok')}, "
                          f"exit {c.get('exit')}, hung {c.get('hung')}")

    md = ["# rclemel benchmark report", ""]
    if noisy:
        md += [
            f"> **PRELIMINARY, NOISY.** Profile `{cond['profile']}`, load average {min(loads):.1f} to "
            f"{max(loads):.1f} on {cond['nproc']} logical CPUs while the cells ran. These numbers show "
            "that the harness works. They are not results: rerun `bench/run.sh full` on a quiet "
            "machine before quoting any of them.",
            "",
        ]
    md += ["## Conditions", "", "```json", json.dumps(cond, indent=2), "```", ""]

    series = {}  # (metric, impl) -> [(size, value)] for graphs

    def latency_block(scenario, impls, key, expected, title, note):
        rows = {"p50": {}, "p99": {}, "max": {}, "lost": {}}
        sizes = sorted({c["size"] for c in cells if c["scenario"] == scenario})
        for impl in impls:
            for s in sizes:
                st = []
                for c in by.get((scenario, impl, s), []):
                    r = c["result"] or {}
                    if key in r:
                        st.append(latency_stats(r[key], expected))
                for k in rows:
                    m, text = summary([x[k] for x in st])
                    rows[k][(impl, s)] = text
                    if m is not None and k in ("p50", "p99"):
                        series.setdefault((f"{scenario}_{k}", impl), []).append((s, m))
        out = []
        for k, label in (("p50", "p50"), ("p99", "p99"), ("max", "max")):
            out += table(f"{title}: {label}", "microseconds", rows[k], impls, sizes, note if k == "p50" else "")
        out += table(f"{title}: samples lost", f"messages of {expected}", rows["lost"], impls, sizes)
        return out

    rtt_impls = [i for i in COLORS if any(c["impl"] == i for c in cells if c["scenario"] == "rtt")]
    way_impls = [i for i in COLORS if any(c["impl"] == i for c in cells if c["scenario"] == "oneway")]
    if rtt_impls:
        md += ["## Round trip through an echo node", ""]
        md += latency_block(
            "rtt", rtt_impls, "rtt_ns", settings["count"], "Round trip",
            f"rclcpp `bench ping` sends {settings['count']} stamped messages at {settings['rate']} Hz "
            f"(after {settings['warmup']} for warmup) and times each echo. Only the echo node differs "
            "between columns.",
        )
        cpu, rss = {}, {}
        sizes = sorted({c["size"] for c in cells if c["scenario"] == "rtt"})
        for impl in rtt_impls:
            for s in sizes:
                us = [c["dut"] for c in by.get(("rtt", impl, s), []) if c.get("dut")]
                m, cpu[(impl, s)] = summary([u["cpu_pct"] for u in us])
                if m is not None:
                    series.setdefault(("rtt_cpu", impl), []).append((s, m))
                _, rss[(impl, s)] = summary([u["rss_kb"] / 1024 for u in us])
        md += table("CPU of the echo node", "percent of one core, between ping's first measured send and its result", cpu, rtt_impls, sizes)
        md += table("Memory of the echo node", "MiB resident (VmRSS) at the end", rss, rtt_impls, sizes)
    if way_impls:
        md += ["## One way, publisher to subscriber of the same implementation", ""]
        md += latency_block(
            "oneway", way_impls, "lat_ns", settings["count"], "One way",
            "Latency is the subscriber's receive time (after decoding) minus the stamp the publisher "
            "wrote before encoding. Both processes stamp with CLOCK_MONOTONIC on one machine.",
        )
        cpu = {}
        sizes = sorted({c["size"] for c in cells if c["scenario"] == "oneway"})
        for impl in way_impls:
            for s in sizes:
                cs = by.get(("oneway", impl, s), [])
                _, p = summary([c["pub"]["cpu_pct"] for c in cs if c.get("pub")])
                _, q = summary([c["sub"]["cpu_pct"] for c in cs if c.get("sub")])
                cpu[(impl, s)] = f"{p} / {q}"
        md += table("CPU, publisher / subscriber", "percent of one core while publishing", cpu, way_impls, sizes)

    flood = [c for c in cells if c["scenario"] == "throughput"]
    if flood:
        impls = [i for i in COLORS if any(c["impl"] == i for c in flood)]
        sizes = sorted({c["size"] for c in flood})
        rate, mbs, lost, cpu = {}, {}, {}, {}
        for impl in impls:
            for s in sizes:
                rs, ms, ls, cs = [], [], [], []
                for c in by.get(("throughput", impl, s), []):
                    r = c["result"] or {}
                    if r.get("got", 0) > 1 and r["last_ns"] > r["first_ns"]:
                        per_s = (r["got"] - 1) / ((r["last_ns"] - r["first_ns"]) / 1e9)
                        rs.append(per_s)
                        ms.append(per_s * s / (1 << 20))
                    if r:
                        ls.append(settings["flood_count"] - r.get("got", 0))
                    if c.get("sub") and c.get("pub"):
                        cs.append((c["pub"]["cpu_pct"], c["sub"]["cpu_pct"]))
                m, rate[(impl, s)] = summary(rs)
                mm, mbs[(impl, s)] = summary(ms)
                if mm is not None:
                    series.setdefault(("throughput_mibs", impl), []).append((s, mm))
                _, lost[(impl, s)] = summary(ls)
                cpu[(impl, s)] = " / ".join(summary([x[k] for x in cs])[1] for k in (0, 1))
        md += ["## Throughput, publisher back to back", "",
               f"The publisher sends {settings['flood_count']} messages with no pause. The rate is "
               "the subscriber's received count over the time from its first to its last receive. "
               "Reliable keep_last 16 lets a slow subscriber lose messages, so read the rate together "
               "with the losses.", ""]
        md += table("Received rate", "messages per second", rate, impls, sizes)
        md += table("Received bandwidth", "MiB of data per second", mbs, impls, sizes)
        md += table("Lost", f"messages of {settings['flood_count']}", lost, impls, sizes)
        md += table("CPU, publisher / subscriber", "percent of one core", cpu, impls, sizes)

    stages = [c for c in cells if c["scenario"] == "stages"]
    if stages:
        md += ["## Where the time goes", "",
               "Publish path, one message, nanoseconds, a subscriber matched in another process. "
               "`rmw` is rmw_publish_serialized_message, `rcl` is rcl_publish_serialized_message minus "
               "rmw, `Emela encode` and `decode` are `Message.encode` and `decode` in a loop, and the "
               "boundary is Emela's `publish` minus its encode minus rcl's publish. Rows marked "
               "*inferred* subtract numbers measured in different processes.", "",
               "| size | rclcpp serialize | rclcpp publish | rmw (DDS write) | rcl | Emela encode | Emela decode | Emela publish | boundary (inferred) |",
               "|---|---|---|---|---|---|---|---|---|"]
        for s in sorted({c["size"] for c in stages}):
            vals = defaultdict(list)
            for c in by[("stages", "both", s)]:
                r = c["result"]
                cp, em = r.get("rclcpp") or {}, r.get("emela") or {}
                codec = em.get("codec") or {}
                for k, v in (
                    ("ser", cp.get("serialize_ns")), ("pub", cp.get("publish_ns")),
                    ("rmw", cp.get("rmw_publish_ns")),
                    ("rcl", cp.get("rcl_publish_ns", 0) - cp.get("rmw_publish_ns", 0) if cp else None),
                    ("enc", codec.get("encode_ns")), ("dec", codec.get("decode_ns")),
                    ("epub", em.get("publish_ns")),
                    ("bnd", em["publish_ns"] - codec["encode_ns"] - cp["rcl_publish_ns"]
                     if em.get("publish_ns") and codec and cp.get("rcl_publish_ns") else None),
                ):
                    vals[k].append(v)
            md.append(f"| {human(s)} | " + " | ".join(summary(vals[k])[1] for k in
                      ("ser", "pub", "rmw", "rcl", "enc", "dec", "epub", "bnd")) + " |")
        md.append("")

    md += suspend_section(cells, by, settings)

    if rtt_impls:
        md += ["## The echo ladder", "",
               "Each echo node adds one layer to the row above it, so the difference of the round trip "
               "p50 (medians over repeats) between adjacent rows is that layer's cost, inferred.", "",
               "| step | adds | " + " | ".join(human(s) for s in sorted({c["size"] for c in cells if c["scenario"] == "rtt"})) + " |",
               "|---|---|" + "---|" * len({c["size"] for c in cells if c["scenario"] == "rtt"})]
        p50 = {(i, s): v for (m, i), pts in series.items() if m == "rtt_p50" for s, v in pts}
        steps = [("rclcpp_raw", "rcl", "rclcpp executor"), ("rclcpp", "rclcpp_raw", "rclcpp deserialize + serialize"),
                 ("driven_raw", "rcl", "C-driven: one Emela launch, reply parsing, copies"),
                 ("driven", "driven_raw", "Emela decode + encode"),
                 ("events", "driven", "Emela scheduler and rmw callback wake"),
                 ("waitset", "events", "wait-set thread instead of rmw callbacks")]
        for a, b, what in steps:
            if a in rtt_impls and b in rtt_impls:
                cells_ = [f"{p50[(a, s)] - p50[(b, s)]:+.1f} us" if (a, s) in p50 and (b, s) in p50 else "n/a"
                          for s in sorted({c["size"] for c in cells if c["scenario"] == "rtt"})]
                md.append(f"| {LABELS[a]} - {LABELS[b]} | {what} | " + " | ".join(cells_) + " |")
        md.append("")

    md += ["## Errors", ""] + ([f"- {e}" for e in errors] if errors else ["None: every cell printed a result and every process exited."]) + [""]
    md += ["## Graphs", ""]
    for name in graphs(run, series, noisy, loads):
        md.append(f"![{name}]({name})")
    (run / "report.md").write_text("\n".join(md) + "\n")
    print(run / "report.md")


def suspend_section(cells, by, settings):
    """#48: is a `suspend fn publish` slower? The runs of docs/design/decision-suspend-publish.md."""
    out = []
    micro = [c for c in cells if c["scenario"] == "micro"]
    e2e = [c for c in cells if c["scenario"].startswith("suspend")]
    if not micro and not e2e:
        return out
    out += ["## #48: the cost of a `suspend fn publish`", "",
            "The runs of docs/design/decision-suspend-publish.md. They give the numbers its reading "
            "rules need. They do not decide anything by themselves.", ""]
    if micro:
        out += ["### Micro: ns per publish through null ports, one pinned core", "",
                "V0 `fn` all the way down, V1 both operations `suspend fn` resumed on the spot, V2 V0 "
                "plus a pass-through port layer, V3 V0 plus one background task per message (only "
                "`start` is timed; the tasks run between batches). Each run is batches of 10,000 "
                "publishes of 16 B. Median and p99 are over a run's batches, then the median over runs "
                "(range over runs).", "",
                "| variant | median ns | p99 ns | max RSS MiB | vs V0 (median) |", "|---|---|---|---|---|"]
        med = {}
        for v in ("v0", "v1", "v2", "v3"):
            runs = [c for c in micro if c["impl"] == v and c["result"]]
            m, mt = summary([statistics.median(c["result"]["ns_per_publish"]) for c in runs])
            _, pt = summary([pct(c["result"]["ns_per_publish"], 0.99) for c in runs])
            _, rt = summary([c["maxrss_kb"] / 1024 for c in runs if c.get("maxrss_kb")])
            med[v] = m
            ratio = f"{100 * (m / med['v0'] - 1):+.0f} %" if m is not None and med.get("v0") else "n/a"
            out.append(f"| {v.upper()} | {mt} | {pt} | {rt} | {ratio} |")
        out.append("")
    for scenario, title in (("suspend_1khz", "1 kHz"), ("suspend_flood", "back to back")):
        cs = [c for c in e2e if c["scenario"] == scenario]
        if not cs:
            continue
        expected = settings["count"] if scenario == "suspend_1khz" else settings["flood_count"]
        out += [f"### End to end, Events talker and listener, {title}", "",
                "V0 calls `publish`; V1 calls it through `Send`, one `suspend fn` resumed on the spot. "
                "Latency is one way. CPU is the publisher's.", "",
                "| size | variant | p50 us | p99 us | max us | lost | publisher CPU % | p50 vs V0 |",
                "|---|---|---|---|---|---|---|---|"]
        for size in sorted({c["size"] for c in cs}):
            base = None
            for impl, label in (("events", "V0"), ("events_v1", "V1")):
                runs = by.get((scenario, impl, size), [])
                st = [latency_stats(c["result"]["lat_ns"], expected) for c in runs if c["result"]]
                m50, t50 = summary([x["p50"] for x in st])
                cpu = summary([c["pub"]["cpu_pct"] for c in runs if c.get("pub")])[1]
                base = m50 if impl == "events" else base
                ratio = f"{100 * (m50 / base - 1):+.0f} %" if impl != "events" and m50 and base else ""
                out.append(f"| {human(size)} | {label} | {t50} | {summary([x['p99'] for x in st])[1]} | "
                           f"{summary([x['max'] for x in st])[1]} | {summary([x['lost'] for x in st])[1]} | {cpu} | {ratio} |")
        out.append("")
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
            fig.text(0.01, 0.01, f"load average {min(loads):.1f}-{max(loads):.1f} while measured; not a result",
                     fontsize=7, color="#9c9c9c")
        fig.tight_layout()
        name = f"{metric}.png"
        fig.savefig(run / name)
        plt.close(fig)
        made.append(name)
    return made


if __name__ == "__main__":
    main()
