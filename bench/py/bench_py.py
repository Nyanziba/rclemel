"""The rclpy side of the benchmark (bench/README.md): the echo node, the one-way publisher and the
subscriber, with the topics, QoS and output of the rclcpp and Emela programs.

  bench_py.py echo
  bench_py.py pub <size> <rate_hz> <count> <warmup>
  bench_py.py sub <size> <count> <warmup>       until count or SIGINT
"""

import array
import json
import struct
import sys
import time

import rclpy
from rclpy.impl.implementation_singleton import rclpy_implementation as _rclpy
from rclpy.executors import ExternalShutdownException, SingleThreadedExecutor
from rclpy.qos import DurabilityPolicy, HistoryPolicy, QoSProfile, ReliabilityPolicy
from std_msgs.msg import UInt8MultiArray

STAMP = 16
SETTLE_S = 2.0
QOS = QoSProfile(
    history=HistoryPolicy.KEEP_LAST,
    depth=16,
    reliability=ReliabilityPolicy.RELIABLE,
    durability=DurabilityPolicy.VOLATILE,
)


def echo():
    node = rclpy.create_node("bench_echo")
    pub = node.create_publisher(UInt8MultiArray, "bench/pong", QOS)
    node.create_subscription(UInt8MultiArray, "bench/ping", pub.publish, QOS)
    rclpy.spin(node)


def rss_kb():
    with open("/proc/self/status") as f:
        return next((int(l.split()[1]) for l in f if l.startswith("VmRSS")), -1)


def publish(size, rate, count, warmup):
    node = rclpy.create_node("bench_pub")
    pub = node.create_publisher(UInt8MultiArray, "bench/oneway", QOS)
    time.sleep(SETTLE_S)
    msg = UInt8MultiArray()
    msg.data = array.array("B", bytes(size))
    start = time.monotonic_ns()
    period = 1_000_000_000 // rate if rate > 0 else 0
    failed = t0 = cpu0 = 0
    for i in range(warmup + count):
        if period:
            left = start + i * period - time.monotonic_ns()
            if left > 0:
                time.sleep(left / 1e9)
        if i == warmup:
            print("begin", flush=True)
            t0, cpu0 = time.monotonic_ns(), time.process_time_ns()
        struct.pack_into("<qq", msg.data, 0, i, time.monotonic_ns())
        try:
            pub.publish(msg)
        except _rclpy.RCLError:
            failed += 1
    wall, cpu = time.monotonic_ns() - t0, time.process_time_ns() - cpu0
    print("end", flush=True)
    out = {"role": "pub", "sent": count, "failed": failed, "wall_ns": wall, "cpu_ns": cpu, "rss_kb": rss_kb()}
    print(json.dumps(out), flush=True)
    time.sleep(SETTLE_S)


def subscribe(size, count, warmup):
    """Takes until `count` messages after the warmup have arrived, or until SIGINT."""
    node = rclpy.create_node("bench_sub")
    seqs, lat = [], []
    tally = {"bad": 0, "first_ns": 0, "last_ns": 0, "cpu_first": 0, "cpu_last": 0}

    def on_message(m):
        t = time.monotonic_ns()
        if len(m.data) < STAMP:
            tally["bad"] += 1
            return
        seq, sent = struct.unpack_from("<qq", m.data, 0)
        if seq < warmup:
            return
        if len(m.data) != size:
            tally["bad"] += 1
            return
        if not lat:
            tally["first_ns"], tally["cpu_first"] = t, time.process_time_ns()
        tally["last_ns"], tally["cpu_last"] = t, time.process_time_ns()
        seqs.append(seq)
        lat.append(t - sent)

    node.create_subscription(UInt8MultiArray, "bench/oneway", on_message, QOS)
    executor = SingleThreadedExecutor()
    executor.add_node(node)
    try:
        while len(lat) < count:
            executor.spin_once(timeout_sec=0.1)
    except (KeyboardInterrupt, ExternalShutdownException):
        pass
    out = {"role": "sub", "got": len(lat), "bad": tally["bad"], "first_ns": tally["first_ns"],
           "last_ns": tally["last_ns"], "cpu_ns": tally["cpu_last"] - tally["cpu_first"],
           "rss_kb": rss_kb(), "seq": seqs, "lat_ns": lat}
    print(json.dumps(out), flush=True)


def main():
    role, nums = sys.argv[1], [int(a) for a in sys.argv[2:]]
    rclpy.init()
    try:
        {"echo": echo, "pub": publish, "sub": subscribe}[role](*nums)
    except (KeyboardInterrupt, ExternalShutdownException):
        pass
    finally:
        rclpy.try_shutdown()


if __name__ == "__main__":
    main()
