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
import queue
import signal
import subprocess
import sys
import threading
import time
import traceback
from datetime import datetime, timezone
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CPP = ROOT / "bench/build/bench"
PY = ROOT / "bench/py/bench_py.py"
MAIN = ROOT / "target/emela/native/main"
# The same program built with -DEMELA_ALLOC_STATS: its runtime prints allocation counts at exit.
MAIN_ALLOC = ROOT / "target/emela/native-alloc/main"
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
        settle_load=None,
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
        settle_load=1.0,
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

# Publisher and subscriber commands of each implementation, without their numbers.
ONE_WAY_CMDS = {
    "rclcpp": ([CPP, "pub"], [CPP, "sub"]),
    "rclpy": ([sys.executable, PY, "pub"], [sys.executable, PY, "sub"]),
    "events": ([MAIN, "bench", "pub", "events"], [MAIN, "bench", "sub", "events"]),
    "waitset": ([MAIN, "bench", "pub", "ws"], [MAIN, "bench", "sub", "ws"]),
    "events_v1": ([MAIN, "bench", "pub_v1", "events"], [MAIN, "bench", "sub", "events"]),
}
ONE_WAY = ["rclcpp", "rclpy", "events", "waitset"]

# #48 (docs/design/decision-suspend-publish.md, PR #51). Its four measurements:
#   pubcall_shm, pubcall_udp  time of each rcl_publish_serialized_message, KEEP_LAST 10, 100 B and 64 KiB;
#                             UDP is ROS's own switch (UDPv4 only, localhost discovery)
#   stall                     the same call under KEEP_ALL with max_samples set by bench/stall_profile.xml
#   suspend_1khz, suspend_flood, micro   V0 against V1 (and V2, V3 in the micro case)
#   fifo                      whether equal sleeps wake in the order they started
SUSPEND = ["events", "events_v1"]
SUSPEND_SIZES = [100, 65536]
SUSPEND_PIN = {"pub": "2", "sub": "4"}
MICRO = ["v0", "v1", "v2", "v3"]
MICRO_CPU = "2"
PUBCALL_ENV = {
    "pubcall_shm": {},
    "pubcall_udp": {"FASTDDS_BUILTIN_TRANSPORTS": "UDPv4", "ROS_AUTOMATIC_DISCOVERY_RANGE": "LOCALHOST"},
}
STALL_ENV = {"FASTDDS_DEFAULT_PROFILES_FILE": str(ROOT / "bench/stall_profile.xml")}

SCENARIOS = ["rtt", "oneway", "throughput", "stages", "pubcall_shm", "pubcall_udp", "stall",
             "suspend_1khz", "suspend_flood", "micro", "fifo"]
SKIPPED = {
    "rclrs": "not installed: the WSL machine has no Rust toolchain, and ros2_rust (colcon-ros-cargo, "
    "rosidl_generator_rs, message crates) would have to be built from source against Lyrical "
    "(bench/README.md)",
}

# CPU sets when --pin: the program under test and the measuring program on disjoint P-cores.
PIN = {"dut": "2,3", "peer": "4,5"}
STARTUP_S = {"rclpy": 2.5}
DEFAULT_STARTUP_S = 1.5


def env(extra=None):
    """The environment of every program; a None value in `extra` removes that variable."""
    e = dict(os.environ)
    e["ROS_DOMAIN_ID"] = DOMAIN
    e.setdefault("FASTDDS_BUILTIN_TRANSPORTS", "SHM")
    e.setdefault("RMW_IMPLEMENTATION", "rmw_fastrtps_cpp")
    e["PYTHONUNBUFFERED"] = "1"
    for k, v in (extra or {}).items():
        if v is None:
            e.pop(k, None)
        else:
            e[k] = v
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
    if "VmRSS" not in kb:
        return None
    return {"t": time.monotonic(), "cpu_s": run_ns / 1e9, "rss_kb": kb["VmRSS"], "hwm_kb": kb.get("VmHWM")}


def usage(a, b):
    """CPU percent of one core between two samples, and memory at the second."""
    if not a or not b or b["t"] <= a["t"]:
        return None
    return {
        "cpu_pct": round(100 * (b["cpu_s"] - a["cpu_s"]) / (b["t"] - a["t"]), 2),
        "rss_kb": b["rss_kb"],
        "hwm_kb": b["hwm_kb"],
    }


class Proc:
    """A program of a cell in its own process group, its stdout read line by line on a thread."""

    def __init__(self, name, cmd, logdir, pin=None, extra_env=None):
        self.name = name
        self.err = open(logdir / f"{name}.stderr", "w")
        prefix = ["taskset", "-c", pin] if pin else []
        self.p = subprocess.Popen(
            prefix + [str(c) for c in cmd],
            stdout=subprocess.PIPE,
            stderr=self.err,
            env=env(extra_env),
            text=True,
            cwd=ROOT,
            start_new_session=True,
        )
        self.q = queue.Queue()
        threading.Thread(target=self._read, daemon=True).start()
        self.code = None
        self.hung = False

    def _read(self):
        for line in self.p.stdout:
            self.q.put(line.rstrip("\n"))
        self.q.put(None)

    def lines(self, deadline):
        """Yields stdout lines until EOF or the deadline (monotonic seconds)."""
        while True:
            try:
                line = self.q.get(timeout=max(0.0, deadline - time.monotonic()))
            except queue.Empty:
                return
            if line is None:
                self.q.put(None)
                return
            yield line

    def json(self, deadline):
        """The first JSON line still unread before the deadline, or None."""
        for line in self.lines(deadline):
            if line.startswith("{"):
                return json.loads(line)
        return None

    def stop(self, wait_s=10, grace=0):
        """Waits `grace` seconds for the program to end by itself, then SIGINT to its process group,
        then SIGKILL after `wait_s`. Idempotent."""
        if self.code is None:
            try:
                self.p.wait(grace)
            except subprocess.TimeoutExpired:
                pass
            if self.p.poll() is None:
                os.killpg(self.p.pid, signal.SIGINT)
            try:
                self.code = self.p.wait(wait_s)
            except subprocess.TimeoutExpired:
                os.killpg(self.p.pid, signal.SIGKILL)
                self.code, self.hung = self.p.wait(), True
            self.err.close()
        return self.code


class Cell:
    """The programs of one cell; leaving it stops every one that is still running."""

    def __init__(self, logdir):
        self.logdir, self.procs = logdir, []

    def start(self, name, cmd, pin=None, extra_env=None):
        p = Proc(name, cmd, self.logdir, pin, extra_env)
        self.procs.append(p)
        return p

    def __enter__(self):
        return self

    def __exit__(self, *_):
        for p in reversed(self.procs):
            p.stop()

    def outcome(self):
        return {"exit": {p.name: p.code for p in self.procs}, "hung": [p.name for p in self.procs if p.hung]}


def run_rtt(impl, size, prof, pin, logdir):
    rate, count, warmup = prof["rate"], prof["count"], prof["warmup"]
    with Cell(logdir) as cell:
        dut = cell.start("dut", ECHO[impl], pin and PIN["dut"])
        time.sleep(STARTUP_S.get(impl, DEFAULT_STARTUP_S))
        ping = cell.start("ping", [CPP, "ping", size, rate, count, warmup, 3000], pin and PIN["peer"])
        budget = 15 + (count + warmup) / rate + 5
        begin = end = result = None
        for line in ping.lines(time.monotonic() + budget):
            if line == "begin":
                begin = proc_sample(dut.p.pid)
            elif line == "end":
                end = proc_sample(dut.p.pid)
            elif line.startswith("{"):
                result = json.loads(line)
                break
        ping.stop(grace=5)
    return {"result": result, "dut": usage(begin, end), **cell.outcome()}


def run_one_way(impl, size, rate, count, warmup, pins, logdir):
    pub_cmd, sub_cmd = ONE_WAY_CMDS[impl]
    sends = (count + warmup) / (rate or 2000) + (count + warmup) * size / 20e6
    with Cell(logdir) as cell:
        sub = cell.start("sub", sub_cmd + [size, count, warmup], pins.get("sub"))
        time.sleep(STARTUP_S.get(impl, DEFAULT_STARTUP_S))
        pub = cell.start("pub", pub_cmd + [size, rate, count, warmup], pins.get("pub"))
        pub_result = pub.json(time.monotonic() + 20 + 2 * sends)
        result = sub.json(time.monotonic() + 5 + (0 if pub_result else 5))
        if result is None:
            sub.stop()
            result = sub.json(time.monotonic() + 1)
        pub.stop(wait_s=15, grace=5)
    return {"result": result, "pub_result": pub_result, **cell.outcome()}


def run_stages(size, prof, pin, logdir):
    iters = max(20, min(20000, prof["stage_bytes"] // size))
    out = {}
    with Cell(logdir) as cell:
        for name, cmd in (
            ("rclcpp", [CPP, "stages", size, iters]),
            ("emela", [MAIN, "bench", "publish_cost", size, iters]),
        ):
            sink = cell.start(f"sink_{name}", [CPP, "sink"], pin and PIN["peer"])
            time.sleep(DEFAULT_STARTUP_S)
            prog = cell.start(f"stages_{name}", cmd, pin and PIN["dut"])
            out[name] = prog.json(time.monotonic() + 60 + iters * size / 50e6)
            prog.stop(grace=10)
            sink.stop()
            out[f"{name}_sink"] = sink.json(time.monotonic() + 1)
    return {"result": out, "iters": iters, **cell.outcome()}


def run_pubcall(size, prof, extra_env, logdir, depth=10, topic="bench/oneway", reader=None):
    count, rate = (prof["count"], 1000) if reader is None else (100, 100)
    with Cell(logdir) as cell:
        sink = cell.start("reader", reader or [CPP, "sink"], extra_env=extra_env)
        time.sleep(DEFAULT_STARTUP_S)
        prog = cell.start("pubcall", [CPP, "pubcall", size, count, rate, depth, topic], extra_env=extra_env)
        result = prog.json(time.monotonic() + 30 + count / rate + count * 0.2)
        prog.stop(grace=5)
    return {"result": result, "transport_env": extra_env, **cell.outcome()}


def run_micro(variant, prof, logdir):
    """Times the variant on the normal build, then counts objects allocated per publish on the
    -DEMELA_ALLOC_STATS build: the total of a run of all batches minus that of a run of one batch."""
    batches = prof["micro_batches"]
    with Cell(logdir) as cell:
        p = cell.start("micro", ["/usr/bin/time", "-f", "maxrss_kb %M", MAIN, "bench", "micro", variant, batches, 10000],
                       MICRO_CPU)
        result = p.json(time.monotonic() + 600)
        p.stop(wait_s=30, grace=10)
        totals, alloc_errors = [], []
        for n in (1, batches):
            a = cell.start(f"alloc_{n}", [MAIN_ALLOC, "bench", "micro", variant, n, 10000], MICRO_CPU)
            r = a.json(time.monotonic() + 600)
            a.stop(wait_s=30, grace=10)
            lines = (logdir / f"alloc_{n}.stderr").read_text().splitlines()
            total = next((int(l.split()[1]) for l in lines if l.startswith("emela-alloc-total")), None)
            if total is None:
                alloc_errors.append(f"the {n}-batch counting run printed no emela-alloc-total")
            if not r or r.get("port_calls") != n * 10000:
                alloc_errors.append(f"the {n}-batch counting run did not publish {n * 10000} times")
            totals.append(total)
    stderr = (logdir / "micro.stderr").read_text().splitlines()
    rss = [int(l.split()[1]) for l in stderr if l.startswith("maxrss_kb")]
    per = (totals[1] - totals[0]) / ((batches - 1) * 10000) if None not in totals and batches > 1 else None
    return {"result": result, "maxrss_kb": rss[0] if rss else None, "alloc_totals": totals,
            "allocs_per_publish": per, "alloc_errors": alloc_errors, **cell.outcome()}


def run_fifo(logdir):
    with Cell(logdir) as cell:
        fifo = cell.start("fifo", [MAIN, "bench", "fifo", 100, 50])
        result = fifo.json(time.monotonic() + 120)
        fifo.stop(grace=10)
    return {"result": result, **cell.outcome()}


def run_cell(scenario, impl, size, prof, args, logdir):
    if scenario == "rtt":
        return run_rtt(impl, size, prof, args.pin, logdir)
    pins = {"pub": PIN["peer"], "sub": PIN["dut"]} if args.pin else {}
    if scenario == "oneway":
        return run_one_way(impl, size, prof["rate"], prof["count"], prof["warmup"], pins, logdir)
    if scenario == "throughput":
        return run_one_way(impl, size, 0, prof["flood_count"], prof["warmup"], pins, logdir)
    if scenario == "suspend_1khz":
        return run_one_way(impl, size, 1000, prof["count"], prof["warmup"], SUSPEND_PIN, logdir)
    if scenario == "suspend_flood":
        return run_one_way(impl, size, 0, prof["flood_count"], prof["warmup"], SUSPEND_PIN, logdir)
    if scenario in PUBCALL_ENV:
        return run_pubcall(size, prof, PUBCALL_ENV[scenario], logdir)
    if scenario == "stall":
        return run_pubcall(size, prof, STALL_ENV, logdir, depth=0, topic="bench/stall",
                           reader=[CPP, "stall_reader", "bench/stall"])
    if scenario == "micro":
        return run_micro(impl, prof, logdir)
    if scenario == "fifo":
        return run_fifo(logdir)
    return run_stages(size, prof, args.pin, logdir)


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
        "fastdds_default_profiles_file": e.get("FASTDDS_DEFAULT_PROFILES_FILE"),
        "pubcall_udp_env": PUBCALL_ENV["pubcall_udp"],
        "stall_env": STALL_ENV,
        "ros_domain_id": DOMAIN,
        "ros_distro": e.get("ROS_DISTRO"),
        "qos": "reliable, volatile, keep_last 16 (pubcall: keep_last 10; stall: keep_all)",
        "pinning": PIN if args.pin else None,
        "suspend_pinning": SUSPEND_PIN,
        "micro_cpu": MICRO_CPU,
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


def settle(limit, max_s=120):
    """Waits until the 1-minute load average is at most `limit`, at most `max_s`. Returns seconds waited."""
    t0 = time.monotonic()
    while limit is not None and loadavg()[0] > limit and time.monotonic() - t0 < max_s:
        time.sleep(5)
    return round(time.monotonic() - t0, 1)


def plan_cells(prof, scenarios, echo_impls, way_impls):
    plan = []
    for rep in range(prof["repeats"]):
        for scenario in scenarios:
            if scenario == "micro":
                plan += [(rep, scenario, v, 16) for v in rotated(MICRO, rep)]
                continue
            if scenario == "fifo":
                plan.append((rep, scenario, "emela", 0))
                continue
            sizes = {"throughput": prof["throughput_sizes"], "stall": [100]}.get(
                scenario, SUSPEND_SIZES if scenario.startswith(("suspend", "pubcall")) else prof["sizes"])
            for si, size in enumerate(sizes):
                if scenario in ("stages", "stall") or scenario.startswith("pubcall"):
                    plan.append((rep, scenario, "rcl" if scenario != "stages" else "both", size))
                    continue
                impls = {"rtt": echo_impls, "suspend_1khz": SUSPEND, "suspend_flood": SUSPEND}.get(scenario, way_impls)
                plan += [(rep, scenario, impl, size) for impl in rotated(impls, rep + si)]
    return plan


def exit_on_signal(signum, _frame):
    raise SystemExit(f"run.py: signal {signum}")


def main():
    # Turn SIGTERM and SIGHUP into SystemExit, so the open cell stops its programs on the way out.
    signal.signal(signal.SIGTERM, exit_on_signal)
    signal.signal(signal.SIGHUP, exit_on_signal)
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--profile", choices=PROFILES, default="smoke")
    ap.add_argument("--repeats", type=int)
    ap.add_argument("--count", type=int, help="measured messages per latency cell")
    ap.add_argument("--flood-count", type=int, help="messages per throughput cell")
    ap.add_argument("--sizes", help="comma-separated data sizes in bytes (at least 16)")
    ap.add_argument("--scenarios", default=",".join(SCENARIOS))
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
    for exe in (CPP, MAIN) + ((MAIN_ALLOC,) if "micro" in args.scenarios.split(",") else ()):
        if not exe.exists():
            sys.exit(f"missing {exe}: run bench/run.sh, which builds it")
    scenarios = args.scenarios.split(",")
    unknown = set(scenarios) - set(SCENARIOS)
    if unknown:
        sys.exit(f"unknown scenarios {sorted(unknown)}; known: {SCENARIOS}")
    picked = args.impls.split(",") if args.impls else None
    echo_impls = [i for i in ECHO if not picked or i in picked]
    way_impls = [i for i in ONE_WAY if not picked or i in picked]

    out = args.out or ROOT / "bench/results" / datetime.now().strftime("%Y%m%d-%H%M%S")
    logs = out / "logs"
    logs.mkdir(parents=True, exist_ok=True)
    (out / "conditions.json").write_text(json.dumps(conditions(args, prof), indent=2) + "\n")
    plan = plan_cells(prof, scenarios, echo_impls, way_impls)
    print(f"{len(plan)} cells -> {out}", flush=True)
    with open(out / "cells.jsonl", "a") as cells:
        for n, (rep, scenario, impl, size) in enumerate(plan, 1):
            waited = settle(prof["settle_load"])
            before, t0 = loadavg(), time.monotonic()
            logdir = logs / f"{n:04d}_{scenario}_{impl}_{size}"
            logdir.mkdir()
            try:
                cell = run_cell(scenario, impl, size, prof, args, logdir)
            except Exception:
                cell = {"result": None, "error": traceback.format_exc(limit=3)}
            cell.update(scenario=scenario, impl=impl, size=size, repeat=rep, settle_wait_s=waited,
                        loadavg_before=before, loadavg_after=loadavg(), wall_s=round(time.monotonic() - t0, 1))
            cells.write(json.dumps(cell) + "\n")
            cells.flush()
            ok = cell.get("result") is not None and not cell.get("hung") and "error" not in cell
            print(f"[{n}/{len(plan)}] {scenario} {impl} {size} B: {'ok' if ok else 'FAILED'} load {before[0]}", flush=True)
    print(out)


if __name__ == "__main__":
    main()
