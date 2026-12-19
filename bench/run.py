#!/usr/bin/env python3
"""Runs the benchmark matrix (bench/README.md) and writes one JSON line per cell.

  python3 bench/run.py --profile smoke|full [--repeats N] [--sizes 64,4096] [--pin] [--out DIR]

A cell is one scenario, one implementation, one message size and one repeat. Within a repeat, the
cells of one scenario and size run back to back in a rotated implementation order, so drift and
warm caches favour no implementation. Every cell records the load average before and after it.
"""

import argparse
import json
import os
import platform
import selectors
import signal
import subprocess
import sys
import time
from datetime import datetime, timezone
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CPP = ROOT / "bench/build/bench"
PY = ROOT / "bench/py/bench_py.py"
MAIN = ROOT / "target/emela/native/main"
DOMAIN = os.environ.get("ROS_DOMAIN_ID", "69")

PROFILES = {
    "smoke": dict(
        sizes=[64, 65536, 1048576],
        throughput_sizes=[64, 65536],
        repeats=1,
        rate=100,
        count=200,
        warmup=20,
        flood_count=2000,
        stage_bytes=8 << 20,
        micro_batches=20,
    ),
    "full": dict(
        sizes=[16, 64, 256, 1024, 4096, 16384, 65536, 262144, 1048576, 4194304],
        throughput_sizes=[64, 1024, 16384, 262144, 1048576],
        repeats=5,
        rate=100,
        count=1000,
        warmup=100,
        flood_count=20000,
        stage_bytes=64 << 20,
        micro_batches=100,
    ),
}

# The echo nodes, ordered as a ladder: each step adds one layer to the one before (README).
ECHO = {
    "rcl": [CPP, "rcl_echo"],
    "rclcpp_raw": [CPP, "echo_raw"],
    "rclcpp": [CPP, "echo"],
    "rclpy": [sys.executable, PY, "echo"],
    "driven_raw": [MAIN, "driven", "bench_echo_raw"],
    "driven": [MAIN, "driven", "bench_echo"],
    "events": [MAIN, "bench", "echo", "events"],
    "waitset": [MAIN, "bench", "echo", "ws"],
}


def one_way(kind):
    """The publisher and subscriber commands of an implementation, without their numbers."""
    return {
        "rclcpp": ([CPP, "pub"], [CPP, "sub"]),
        "rclpy": ([sys.executable, PY, "pub"], [sys.executable, PY, "sub"]),
        "events": ([MAIN, "bench", "pub", "events"], [MAIN, "bench", "sub", "events"]),
        "waitset": ([MAIN, "bench", "pub", "ws"], [MAIN, "bench", "sub", "ws"]),
        "events_v1": ([MAIN, "bench", "pub_v1", "events"], [MAIN, "bench", "sub", "events"]),
    }[kind]


ONE_WAY = ["rclcpp", "rclpy", "events", "waitset"]

# #48 (docs/design/decision-suspend-publish.md): `publish` as today (events) against `publish`
# behind a `suspend fn` (events_v1), and the micro variants V0-V3 on one pinned core.
SUSPEND = ["events", "events_v1"]
SUSPEND_SIZES = [100, 65536]
MICRO = ["v0", "v1", "v2", "v3"]
MICRO_CPU = "2"
SKIPPED = {
    "rclrs": "not installed: the WSL machine has no Rust toolchain, and ros2_rust (colcon-ros-cargo, "
    "rosidl_generator_rs, message crates) would have to be built from source against Lyrical "
    "(bench/README.md)",
}

# CPU sets when --pin: the program under test and the measuring program on disjoint P-cores.
PIN = {"dut": "2,3", "peer": "4,5"}
STARTUP_S = {"rclpy": 2.5}
DEFAULT_STARTUP_S = 1.5


def env():
    e = dict(os.environ)
    e["ROS_DOMAIN_ID"] = DOMAIN
    e.setdefault("FASTDDS_BUILTIN_TRANSPORTS", "SHM")
    e.setdefault("RMW_IMPLEMENTATION", "rmw_fastrtps_cpp")
    e["PYTHONUNBUFFERED"] = "1"
    return e


def loadavg():
    return [float(x) for x in Path("/proc/loadavg").read_text().split()[:3]]


def proc_sample(pid):
    """CPU seconds and RSS of a live process. CPU is the sum of its threads' schedstat run time,
    in nanoseconds: /proc/<pid>/stat counts 10 ms ticks, too coarse for a window of a second."""
    try:
        status = Path(f"/proc/{pid}/status").read_text()
        run_ns = 0
        for task in Path(f"/proc/{pid}/task").iterdir():
            try:
                run_ns += int((task / "schedstat").read_text().split()[0])
            except (FileNotFoundError, ProcessLookupError):
                pass
    except (FileNotFoundError, ProcessLookupError):
        return None
    kb = {l.split(":")[0]: int(l.split()[1]) for l in status.splitlines() if l.startswith(("VmRSS", "VmHWM"))}
    threads = int(next(l.split()[1] for l in status.splitlines() if l.startswith("Threads")))
    return {
        "t": time.monotonic(),
        "cpu_s": run_ns / 1e9,
        "rss_kb": kb.get("VmRSS"),
        "hwm_kb": kb.get("VmHWM"),
        "threads": threads,
    }


def usage(a, b):
    """CPU percent of one core between two samples, and memory at the second."""
    if not a or not b or b["t"] <= a["t"]:
        return None
    return {
        "cpu_pct": round(100 * (b["cpu_s"] - a["cpu_s"]) / (b["t"] - a["t"]), 1),
        "rss_kb": b["rss_kb"],
        "hwm_kb": b["hwm_kb"],
        "threads": b["threads"],
    }


class Proc:
    def __init__(self, name, cmd, pin, logdir):
        self.name = name
        self.err = open(logdir / f"{name}.stderr", "w")
        prefix = ["taskset", "-c", pin] if pin else []
        self.p = subprocess.Popen(
            prefix + [str(c) for c in cmd],
            stdout=subprocess.PIPE,
            stderr=self.err,
            env=env(),
            text=True,
            cwd=ROOT,
        )

    def lines(self, deadline):
        """Yields stdout lines until EOF or the deadline (monotonic seconds)."""
        sel = selectors.DefaultSelector()
        sel.register(self.p.stdout, selectors.EVENT_READ)
        while time.monotonic() < deadline:
            if not sel.select(timeout=max(0.0, min(1.0, deadline - time.monotonic()))):
                continue
            line = self.p.stdout.readline()
            if not line:
                return
            yield line.rstrip("\n")

    def stop(self, wait_s=10):
        """SIGINT, then SIGKILL after `wait_s`. Returns (exit code, whether it hung)."""
        if self.p.poll() is None:
            self.p.send_signal(signal.SIGINT)
        try:
            return self.p.wait(wait_s), False
        except subprocess.TimeoutExpired:
            self.p.kill()
            return self.p.wait(), True
        finally:
            self.err.close()


def drain_json(proc, deadline):
    """The first JSON line a program prints before the deadline, or None."""
    for line in proc.lines(deadline):
        if line.startswith("{"):
            return json.loads(line)
    return None


def run_rtt(impl, size, prof, pin, logdir):
    dut = Proc(f"echo_{impl}", ECHO[impl], pin and PIN["dut"], logdir)
    time.sleep(STARTUP_S.get(impl, DEFAULT_STARTUP_S))
    rate, count, warmup = prof["rate"], prof["count"], prof["warmup"]
    budget = 15 + (count + warmup) / rate + 5
    ping = Proc(f"ping_{impl}", [CPP, "ping", size, rate, count, warmup, 3000], pin and PIN["peer"], logdir)
    begin = result = None
    for line in ping.lines(time.monotonic() + budget):
        if line == "begin":
            begin = proc_sample(dut.p.pid)
        elif line.startswith("{"):
            result = json.loads(line)
            break
    end = proc_sample(dut.p.pid)
    ping_code, ping_hung = ping.stop()
    dut_code, dut_hung = dut.stop()
    return {
        "result": result,
        "dut": usage(begin, end),
        "exit": {"ping": ping_code, "dut": dut_code},
        "hung": [n for n, h in (("ping", ping_hung), ("dut", dut_hung)) if h],
    }


def run_one_way(impl, size, rate, count, warmup, pin, logdir, tag):
    pub_cmd, sub_cmd = one_way(impl)
    idle_ms = 4000
    sub = Proc(f"{tag}_sub_{impl}", sub_cmd + [size, count, warmup, idle_ms], pin and PIN["dut"], logdir)
    time.sleep(STARTUP_S.get(impl, DEFAULT_STARTUP_S))
    pub = Proc(f"{tag}_pub_{impl}", pub_cmd + [size, rate, count, warmup], pin and PIN["peer"], logdir)
    budget = 20 + (count + warmup) / (rate or 1000) + 10
    deadline = time.monotonic() + budget
    begin = end = {}
    for line in pub.lines(deadline):
        if line == "begin":
            begin = {"pub": proc_sample(pub.p.pid), "sub": proc_sample(sub.p.pid)}
        elif line == "end":
            end = {"pub": proc_sample(pub.p.pid), "sub": proc_sample(sub.p.pid)}
            break
    result = drain_json(sub, deadline)
    pub_code, pub_hung = pub.stop(wait_s=15)
    sub_code, sub_hung = sub.stop()
    return {
        "result": result,
        "pub": usage(begin.get("pub"), end.get("pub")),
        "sub": usage(begin.get("sub"), end.get("sub")),
        "exit": {"pub": pub_code, "sub": sub_code},
        "hung": [n for n, h in (("pub", pub_hung), ("sub", sub_hung)) if h],
    }


def run_micro(variant, prof, logdir):
    cmd = ["taskset", "-c", MICRO_CPU, "/usr/bin/time", "-f", "maxrss_kb %M",
           MAIN, "bench", "micro", variant, prof["micro_batches"], 10000]
    with open(logdir / "micro.stderr", "w+") as err:
        p = subprocess.run([str(c) for c in cmd], stdout=subprocess.PIPE, stderr=err, env=env(), text=True,
                           cwd=ROOT, timeout=600)
        err.seek(0)
        rss = [int(l.split()[1]) for l in err.read().splitlines() if l.startswith("maxrss_kb")]
    lines = [l for l in p.stdout.splitlines() if l.startswith("{")]
    return {"result": json.loads(lines[0]) if lines else None, "maxrss_kb": rss[0] if rss else None,
            "exit": {"micro": p.returncode}, "hung": []}


def run_stages(size, prof, pin, logdir):
    iters = max(20, min(20000, prof["stage_bytes"] // size))
    out = {}
    for name, cmd in (
        ("rclcpp", [CPP, "stages", size, iters]),
        ("emela", [MAIN, "bench", "publish_cost", size, iters]),
    ):
        sink = Proc(f"sink_{name}", [CPP, "sink"], pin and PIN["peer"], logdir)
        time.sleep(DEFAULT_STARTUP_S)
        prog = Proc(f"stages_{name}", cmd, pin and PIN["dut"], logdir)
        out[name] = drain_json(prog, time.monotonic() + 60 + iters * size / 50e6)
        out[f"{name}_exit"] = prog.stop()[0]
        sink.stop()
        out[f"{name}_sink"] = drain_json(sink, time.monotonic() + 1)
    return {"result": out, "iters": iters}


def conditions(args, prof):
    def sh(cmd):
        try:
            return subprocess.run(cmd, shell=True, capture_output=True, text=True, cwd=ROOT).stdout.strip()
        except OSError:
            return None

    e = env()
    return {
        "started_utc": datetime.now(timezone.utc).isoformat(timespec="seconds"),
        "profile": args.profile,
        "settings": prof,
        "rmw": e["RMW_IMPLEMENTATION"],
        "fastdds_builtin_transports": e["FASTDDS_BUILTIN_TRANSPORTS"],
        "fastrtps_default_profiles_file": e.get("FASTRTPS_DEFAULT_PROFILES_FILE"),
        "ros_domain_id": DOMAIN,
        "ros_distro": e.get("ROS_DISTRO"),
        "qos": "reliable, volatile, keep_last 16",
        "pinning": PIN if args.pin else None,
        "cpu": sh("grep -m1 'model name' /proc/cpuinfo | cut -d: -f2"),
        "nproc": os.cpu_count(),
        "kernel": platform.release(),
        "loadavg_start": loadavg(),
        "mem_available_kb": int(sh("grep MemAvailable /proc/meminfo | awk '{print $2}'") or 0),
        "git": sh("git rev-parse HEAD") + (" (dirty)" if sh("git status --porcelain --untracked-files=no") else ""),
        "emela": sh("$HOME/.emela/bin/emela --version"),
        "emela_cc": "native build of ./run.sh build: cc -O2 (emela 0.29.1 default) plus EMELA_CC_EXTRA="
        + repr(e.get("EMELA_CC_EXTRA", "")),
        "rclcpp_build": "CMake Release (-O3 -DNDEBUG)",
        "python": platform.python_version(),
        "skipped": SKIPPED,
    }


def rotated(xs, k):
    k %= len(xs)
    return xs[k:] + xs[:k]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--profile", choices=PROFILES, default="smoke")
    ap.add_argument("--repeats", type=int)
    ap.add_argument("--count", type=int, help="measured messages per latency cell")
    ap.add_argument("--flood-count", type=int, help="messages per throughput cell")
    ap.add_argument("--sizes", help="comma-separated data sizes in bytes (at least 16)")
    ap.add_argument("--scenarios", default="rtt,oneway,throughput,stages,suspend_1khz,suspend_flood,micro")
    ap.add_argument("--impls", help="comma-separated subset of " + ",".join(ECHO))
    ap.add_argument("--pin", action="store_true", help="taskset the two programs of a cell to " + str(PIN))
    ap.add_argument("--out", type=Path)
    args = ap.parse_args()
    prof = dict(PROFILES[args.profile])
    for key in ("repeats", "count", "flood_count"):
        if getattr(args, key):
            prof[key] = getattr(args, key)
    if args.sizes:
        prof["sizes"] = [int(s) for s in args.sizes.split(",")]
        prof["throughput_sizes"] = [s for s in prof["throughput_sizes"] if s in prof["sizes"]] or prof["sizes"][:1]
    for exe in (CPP, MAIN):
        if not exe.exists():
            sys.exit(f"missing {exe}: run bench/run.sh, which builds it")
    scenarios = args.scenarios.split(",")
    picked = args.impls.split(",") if args.impls else None
    echo_impls = [i for i in ECHO if not picked or i in picked]
    way_impls = [i for i in ONE_WAY if not picked or i in picked]

    out = args.out or ROOT / "bench/results" / datetime.now().strftime("%Y%m%d-%H%M%S")
    logs = out / "logs"
    logs.mkdir(parents=True, exist_ok=True)
    (out / "conditions.json").write_text(json.dumps(conditions(args, prof), indent=2) + "\n")
    cells = open(out / "cells.jsonl", "a")
    plan = []
    for rep in range(prof["repeats"]):
        for scenario in scenarios:
            if scenario == "micro":
                plan += [(rep, scenario, v, 16) for v in rotated(MICRO, rep)]
                continue
            sizes = {"throughput": prof["throughput_sizes"], "suspend_1khz": SUSPEND_SIZES,
                     "suspend_flood": SUSPEND_SIZES}.get(scenario, prof["sizes"])
            for si, size in enumerate(sizes):
                if scenario.startswith("suspend"):
                    plan += [(rep, scenario, impl, size) for impl in rotated(SUSPEND, rep + si)]
                    continue
                if scenario == "stages":
                    plan.append((rep, scenario, "both", size))
                    continue
                impls = echo_impls if scenario == "rtt" else way_impls
                plan += [(rep, scenario, impl, size) for impl in rotated(impls, rep + si)]
    print(f"{len(plan)} cells -> {out}", flush=True)
    for n, (rep, scenario, impl, size) in enumerate(plan, 1):
        before, t0 = loadavg(), time.monotonic()
        logdir = logs / f"{n:04d}_{scenario}_{impl}_{size}"
        logdir.mkdir()
        if scenario == "rtt":
            cell = run_rtt(impl, size, prof, args.pin, logdir)
        elif scenario == "oneway":
            cell = run_one_way(impl, size, prof["rate"], prof["count"], prof["warmup"], args.pin, logdir, "oneway")
        elif scenario == "throughput":
            cell = run_one_way(impl, size, 0, prof["flood_count"], prof["warmup"], args.pin, logdir, "flood")
        elif scenario == "suspend_1khz":
            cell = run_one_way(impl, size, 1000, prof["count"], prof["warmup"], args.pin, logdir, "s1k")
        elif scenario == "suspend_flood":
            cell = run_one_way(impl, size, 0, prof["flood_count"], prof["warmup"], args.pin, logdir, "sflood")
        elif scenario == "micro":
            cell = run_micro(impl, prof, logdir)
        else:
            cell = run_stages(size, prof, args.pin, logdir)
        cell.update(
            scenario=scenario,
            impl=impl,
            size=size,
            repeat=rep,
            loadavg_before=before,
            loadavg_after=loadavg(),
            wall_s=round(time.monotonic() - t0, 1),
        )
        cells.write(json.dumps(cell) + "\n")
        cells.flush()
        ok = cell.get("result") is not None and not cell.get("hung")
        print(f"[{n}/{len(plan)}] {scenario} {impl} {size} B: {'ok' if ok else 'FAILED'} load {before[0]}", flush=True)
    cells.close()
    print(out)


if __name__ == "__main__":
    main()
