"""The rclpy side of the benchmark (bench/README.md): the echo node, the one-way publisher and the
subscriber, with the topics, QoS and output of the rclcpp and Emela programs.

  bench_py.py echo
  bench_py.py pub <size> <rate_hz> <count> <warmup>
  bench_py.py sub <size> <count> <warmup> <idle_ms>
"""

import array
import json
import struct
import sys
import time

import rclpy
from rclpy.executors import ExternalShutdownException, SingleThreadedExecutor
from rclpy.qos import DurabilityPolicy, HistoryPolicy, QoSProfile, ReliabilityPolicy
from std_msgs.msg import UInt8MultiArray

STAMP = 16
SETTLE_S = 2.0
FIRST_MS = 30000  # a subscriber's wait for its first message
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


def publish(size, rate, count, warmup):
    node = rclpy.create_node("bench_pub")
    pub = node.create_publisher(UInt8MultiArray, "bench/oneway", QOS)
    time.sleep(SETTLE_S)
    msg = UInt8MultiArray()
    msg.data = array.array("B", bytes(size))
    start = time.monotonic_ns()
    period = 1_000_000_000 // rate if rate > 0 else 0
    for i in range(warmup + count):
        if period:
            left = start + i * period - time.monotonic_ns()
            if left > 0:
                time.sleep(left / 1e9)
        if i == warmup:
            print("begin", flush=True)
        struct.pack_into("<qq", msg.data, 0, i, time.monotonic_ns())
        pub.publish(msg)
    print("end", flush=True)
    time.sleep(SETTLE_S)


def subscribe(size, count, warmup, idle_ms):
    node = rclpy.create_node("bench_sub")
    lat = []
    tally = {"bad": 0, "max_seq": -1, "first_ns": 0, "last_ns": 0, "heard_ns": time.monotonic_ns()}

    def on_message(m):
        t = time.monotonic_ns()
        tally["heard_ns"] = t
        if len(m.data) < STAMP:
            tally["bad"] += 1
            return
        seq, sent = struct.unpack_from("<qq", m.data, 0)
        if seq < warmup:
            return
        if len(m.data) != size:
            tally["bad"] += 1
        if not lat:
            tally["first_ns"] = t
        tally["last_ns"] = t
        tally["max_seq"] = max(tally["max_seq"], seq)
        lat.append(t - sent)

    node.create_subscription(UInt8MultiArray, "bench/oneway", on_message, QOS)
    executor = SingleThreadedExecutor()
    executor.add_node(node)
    def waited_ms():
        return (time.monotonic_ns() - tally["heard_ns"]) / 1_000_000

    while len(lat) < count and waited_ms() < (idle_ms if lat else FIRST_MS):
        executor.spin_once(timeout_sec=0.01)
    out = {"role": "sub", "got": len(lat), "lat_ns": lat}
    out.update({k: tally[k] for k in ("bad", "max_seq", "first_ns", "last_ns")})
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
