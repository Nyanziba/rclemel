# rclemel benchmark report

> **PRELIMINARY, NOISY.** Profile `smoke`, 1-minute load average 0.1 to 2.7 before the cells, on 20 logical CPUs. These numbers show that the harness works. They are not results: rerun `bench/run.sh full` on a quiet machine before quoting any of them.

## Errors

- pubcall_udp rcl 100 B repeat 0: no subscriber matched in 10 s; pubcall exit 3
- pubcall_udp rcl 64 KiB repeat 0: no subscriber matched in 10 s; pubcall exit 3

## Round trip through an echo node

### Round trip: p50

rclcpp `bench ping` sends 200 stamped messages at 100 Hz (after 20 for warmup) and times each echo. Only the echo node differs between columns.

| size | rcl (C, serialized) | rclcpp serialized | rclcpp | rclpy | C-driven, CDR passed | C-driven | rclemel Events | rclemel WaitSet |
|---|---|---|---|---|---|---|---|---|
| 64 B | 417 | 578 | 507 | 800 | 432 | 499 | 687 | 785 |
| 64 KiB | 505 | 818 | 758 | 895 | 664 | 773 | 599 | 906 |
| 1 MiB | 22052 | 22332 | 21913 | 22744 | 23452 | 23227 | 22379 | 22685 |

Unit: microseconds.

### Round trip: p99

| size | rcl (C, serialized) | rclcpp serialized | rclcpp | rclpy | C-driven, CDR passed | C-driven | rclemel Events | rclemel WaitSet |
|---|---|---|---|---|---|---|---|---|
| 64 B | 611 | 1031 | 964 | 1538 | 845 | 1157 | 1601 | 1573 |
| 64 KiB | 1071 | 1586 | 1668 | 1703 | 1633 | 1608 | 1564 | 1763 |
| 1 MiB | 23115 | 23131 | 22782 | 23849 | 33919 | 24366 | 23259 | 53438 |

Unit: microseconds.

### Round trip: max

| size | rcl (C, serialized) | rclcpp serialized | rclcpp | rclpy | C-driven, CDR passed | C-driven | rclemel Events | rclemel WaitSet |
|---|---|---|---|---|---|---|---|---|
| 64 B | 673 | 1159 | 1133 | 1920 | 1018 | 1938 | 1752 | 2056 |
| 64 KiB | 1164 | 1822 | 1859 | 2077 | 2228 | 1916 | 1634 | 2010 |
| 1 MiB | 32379 | 23477 | 32360 | 33157 | 34491 | 33925 | 23360 | 63224 |

Unit: microseconds.

### Round trip: lost

| size | rcl (C, serialized) | rclcpp serialized | rclcpp | rclpy | C-driven, CDR passed | C-driven | rclemel Events | rclemel WaitSet |
|---|---|---|---|---|---|---|---|---|
| 64 B | 0.0 | 0.0 | 0.0 | 0.0 | 0.0 | 0.0 | 0.0 | 0.0 |
| 64 KiB | 0.0 | 0.0 | 0.0 | 0.0 | 0.0 | 0.0 | 0.0 | 0.0 |
| 1 MiB | 0.0 | 0.0 | 0.0 | 0.0 | 0.0 | 0.0 | 0.0 | 0.0 |

Unit: messages of 200.

### CPU of the echo node

| size | rcl (C, serialized) | rclcpp serialized | rclcpp | rclpy | C-driven, CDR passed | C-driven | rclemel Events | rclemel WaitSet |
|---|---|---|---|---|---|---|---|---|
| 64 B | 2.4 | 2.9 | 2.5 | 7.3 | 2.6 | 3.0 | 4.6 | 6.2 |
| 64 KiB | 3.0 | 5.4 | 5.0 | 8.6 | 4.9 | 5.4 | 4.2 | 6.9 |
| 1 MiB | 10.3 | 12.2 | 9.3 | 20.2 | 25.0 | 24.6 | 13.6 | 17.6 |

Unit: percent of one core while ping sends.

### Memory of the echo node

| size | rcl (C, serialized) | rclcpp serialized | rclcpp | rclpy | C-driven, CDR passed | C-driven | rclemel Events | rclemel WaitSet |
|---|---|---|---|---|---|---|---|---|
| 64 B | 25.3 | 29.8 | 29.8 | 72.0 | 24.2 | 24.3 | 24.6 | 24.5 |
| 64 KiB | 26.5 | 31.1 | 31.0 | 72.0 | 25.8 | 25.8 | 25.8 | 25.8 |
| 1 MiB | 34.6 | 39.2 | 37.4 | 78.2 | 34.7 | 32.8 | 34.8 | 37.0 |

Unit: MiB resident (VmRSS) when ping has sent.

## One way, publisher to subscriber of the same implementation

### One way: p50

Latency is the subscriber's time after `take` or the callback got the decoded message, minus the stamp the publisher wrote before encoding. Both processes stamp with CLOCK_MONOTONIC on one machine. Each sequence number counts once.

| size | rclcpp | rclpy | rclemel Events | rclemel WaitSet |
|---|---|---|---|---|
| 64 B | 269 | 676 | 323 | 196 |
| 64 KiB | 468 | 627 | 513 | 447 |
| 1 MiB | 11521 | 12285 | 12205 | 12495 |

Unit: microseconds.

### One way: p99

| size | rclcpp | rclpy | rclemel Events | rclemel WaitSet |
|---|---|---|---|---|
| 64 B | 738 | 1453 | 734 | 347 |
| 64 KiB | 964 | 1593 | 1220 | 1080 |
| 1 MiB | 21067 | 55716 | 13029 | 73423 |

Unit: microseconds.

### One way: max

| size | rclcpp | rclpy | rclemel Events | rclemel WaitSet |
|---|---|---|---|---|
| 64 B | 909 | 1688 | 949 | 363 |
| 64 KiB | 1117 | 1767 | 1630 | 1143 |
| 1 MiB | 21747 | 73360 | 13305 | 91765 |

Unit: microseconds.

### One way: lost

| size | rclcpp | rclpy | rclemel Events | rclemel WaitSet |
|---|---|---|---|---|
| 64 B | 0.0 | 0.0 | 0.0 | 0.0 |
| 64 KiB | 0.0 | 0.0 | 0.0 | 0.0 |
| 1 MiB | 0.0 | 0.0 | 0.0 | 0.0 |

Unit: messages of 200.

### CPU, publisher / subscriber

| size | rclcpp | rclpy | rclemel Events | rclemel WaitSet |
|---|---|---|---|---|
| 64 B | 1.7 / 2.0 | 3.0 / 8.4 | 2.6 / 2.2 | 1.8 / 1.4 |
| 64 KiB | 2.8 / 3.5 | 3.1 / 7.8 | 3.2 / 4.3 | 3.4 / 4.2 |
| 1 MiB | 8.6 / 7.6 | 6.5 / 18.3 | 7.9 / 15.0 | 8.2 / 14.1 |

Unit: percent of one core: the publisher's from its first to its last measured send, the subscriber's from its first to its last measured receive, each from CLOCK_PROCESS_CPUTIME_ID.

## Throughput, publisher back to back

The publisher sends 2000 messages with no pause. The received rate is the subscriber's count over the time from its first to its last receive. Reliable keep_last 16 lets a slow subscriber lose messages, so read the rate together with the losses.

### Sent rate

| size | rclcpp | rclpy | rclemel Events | rclemel WaitSet |
|---|---|---|---|---|
| 64 B | 89367 | 30431 | 60349 | 135456 |
| 64 KiB | 49074 | 24679 | 32204 | 38883 |

Unit: messages per second, publisher's own clock.

### Received rate

| size | rclcpp | rclpy | rclemel Events | rclemel WaitSet |
|---|---|---|---|---|
| 64 B | 41420 | 12532 | 55183 | 73011 |
| 64 KiB | 13836 | 10186 | 22811 | 21593 |

Unit: messages per second.

### Received bandwidth

| size | rclcpp | rclpy | rclemel Events | rclemel WaitSet |
|---|---|---|---|---|
| 64 B | 2.5 | 0.8 | 3.4 | 4.5 |
| 64 KiB | 865 | 637 | 1426 | 1350 |

Unit: MiB of data per second.

### Lost

| size | rclcpp | rclpy | rclemel Events | rclemel WaitSet |
|---|---|---|---|---|
| 64 B | 1086 | 1174 | 215 | 853 |
| 64 KiB | 1446 | 1167 | 597 | 780 |

Unit: messages of 2000.

### CPU, publisher / subscriber

| size | rclcpp | rclpy | rclemel Events | rclemel WaitSet |
|---|---|---|---|---|
| 64 B | 113 / 119 | 117 / 123 | 110 / 87.7 | 122 / 128 |
| 64 KiB | 111 / 121 | 111 / 132 | 111 / 128 | 113 / 109 |

Unit: percent of one core: the publisher's from its first to its last measured send, the subscriber's from its first to its last measured receive, each from CLOCK_PROCESS_CPUTIME_ID.

## Where the time goes

Publish path, one message, nanoseconds, a subscriber matched in another process; each side takes the median of five interleaved rounds. `rmw` is rmw_publish_serialized_message, `rcl` is rcl_publish_serialized_message minus rmw, `Emela encode` and `decode` are `Message.encode` and `decode` in a loop, and the boundary is Emela's `publish` minus its encode minus rcl's publish. The boundary subtracts numbers measured in different processes, so it is inferred.

| size | rclcpp serialize | rclcpp publish | rmw (DDS write) | rcl | Emela encode | Emela publish | boundary (inferred) |
|---|---|---|---|---|---|---|---|
| 64 B | 1088 | 13938 | 11009 | -39.0 | 934 | 18185 | 6281 |
| 64 KiB | 8077 | 72468 | 54465 | -12064 | 5853 | 55205 | 6951 |
| 1 MiB | 129456 | 489765 | 577366 | 21394 | 282842 | 1181864 | 300262 |

## The echo ladder

Each echo node adds one layer to the one it is compared with, so the difference of the round-trip p50 (medians over repeats) is that layer's cost, inferred. A difference inside the repeats' range is no measurable difference.

| step | adds | 64 B | 64 KiB | 1 MiB |
|---|---|---|---|---|
| rclcpp serialized - rcl (C, serialized) | rclcpp executor | +161.5 us | +312.3 us | +280.2 us |
| rclcpp - rclcpp serialized | rclcpp deserialize + serialize | -70.9 us | -59.8 us | -419.7 us |
| C-driven, CDR passed - rcl (C, serialized) | C-driven: one Emela launch, reply parsing, copies | +14.9 us | +158.9 us | +1399.7 us |
| C-driven - C-driven, CDR passed | Emela decode + encode | +67.0 us | +108.8 us | -225.1 us |
| rclemel Events - C-driven | Emela scheduler and rmw callback wake | +188.3 us | -174.4 us | -847.5 us |
| rclemel WaitSet - rclemel Events | wait-set thread instead of rmw callbacks | +98.3 us | +306.9 us | +305.8 us |

## #48: sender-side waiting and the cost of a `suspend fn publish`

The measurements of docs/design/decision-suspend-publish.md ("What #17 must measure to decide (c)"). They give the numbers its reading rules need and decide nothing by themselves.

### 1 and 2: time of each rcl_publish_serialized_message

`pubcall_shm` and `pubcall_udp` publish at 1 kHz with KEEP_LAST 10 to a matched subscriber, over the default shared memory and over UDPv4 only with localhost discovery. `stall` uses KEEP_ALL with max_samples 16 on both sides (bench/stall_profile.xml) and a reader that never takes, at 100 Hz. Failed calls are the ones rcl refused.

| cell | size | median us | p99 us | max us | calls | failed | first error |
|---|---|---|---|---|---|---|---|
| pubcall_shm | 100 B | 49.3 | 137 | 150 | 200 | 0.0 | - |
| pubcall_shm | 64 KiB | 56.0 | 131 | 400 | 200 | 0.0 | - |
| pubcall_udp | 100 B | n/a | n/a | n/a | n/a | n/a | no subscriber matched in 10 s |
| pubcall_udp | 64 KiB | n/a | n/a | n/a | n/a | n/a | no subscriber matched in 10 s |
| stall | 100 B | 100136 | 100342 | 100632 | 100 | 68.0 | cannot publish data, at ./src/rmw_publish.cpp:120, at ./src/rcl/publisher.c:305 |

Stall, repeat 0: reproduced (68 calls of 90 ms or more, 68 of them refused, 68 refused in all).

### 3a: micro, ns per publish through null ports, one pinned core

V0 `fn` all the way down, V1 both operations `suspend fn` resumed on the spot, V2 V0 plus a pass-through port layer, V3 V0 plus one background task per message, timed until the port has seen every publish of the batch. Batches of 10,000 publishes of 16 B. Median and p99 are over a run's batches, then the median over runs (range over runs). Emela objects per publish come from the -DEMELA_ALLOC_STATS build: all batches minus one batch, over the publishes between. Runtime structures allocated with plain malloc (fibers, sleepers) are not counted, and V3's count includes its polling `sleep(0)` while it waits for its tasks.

| variant | median ns | p99 ns | Emela objects allocated per publish | max RSS MiB | median vs V0 |
|---|---|---|---|---|---|
| V0 | 5.6 | 6.7 | 0.001 | 15.7 | +0 % |
| V1 | 134 | 164 | 2.004 | 15.9 | +2291 % |
| V2 | 7.3 | 8.9 | 0.001 | 15.8 | +31 % |
| V3 | 4204 | 4625 | 15.001 | 33.2 | +75108 % |

### 3b: end to end, Events talker and listener, 1 kHz

V0 calls `publish`. V1 calls it through `Send`, one `suspend fn` resumed on the spot over the real publisher; the doc's V1 also makes the port's `publish` suspend, which the library cannot do without changing `Port`, so this V1 has one suspending layer, not two. Publisher on CPU 2, subscriber on CPU 4. Back to back, latency mostly measures the subscriber's queue, so the sent rate and the publisher's CPU per message are the numbers to read there.

| size | variant | p50 us | p99 us | max us | lost | sent msg/s | publisher CPU us/msg | p50 vs V0 |
|---|---|---|---|---|---|---|---|---|
| 100 B | V0 | 94.0 | 181 | 266 | 0.0 | 1000 | 65.1 |  |
| 100 B | V1 | 88.2 | 219 | 456 | 0.0 | 999 | 68.3 | -6 % |
| 64 KiB | V0 | 156 | 313 | 474 | 0.0 | 999 | 81.6 |  |
| 64 KiB | V1 | 183 | 309 | 431 | 0.0 | 999 | 94.3 | +18 % |

### 3b: end to end, Events talker and listener, back to back

V0 calls `publish`. V1 calls it through `Send`, one `suspend fn` resumed on the spot over the real publisher; the doc's V1 also makes the port's `publish` suspend, which the library cannot do without changing `Port`, so this V1 has one suspending layer, not two. Publisher on CPU 2, subscriber on CPU 4. Back to back, latency mostly measures the subscriber's queue, so the sent rate and the publisher's CPU per message are the numbers to read there.

| size | variant | p50 us | p99 us | max us | lost | sent msg/s | publisher CPU us/msg | p50 vs V0 |
|---|---|---|---|---|---|---|---|---|
| 100 B | V0 | 29.4 | 387 | 3858 | 174 | 72924 | 12.4 |  |
| 100 B | V1 | 29.7 | 214 | 710 | 177 | 75968 | 13.1 | +1 % |
| 64 KiB | V0 | 467 | 8298 | 8464 | 1218 | 50645 | 19.7 |  |
| 64 KiB | V1 | 481 | 10052 | 10112 | 1289 | 53483 | 18.7 | +3 % |

### 4: wake order of equal sleeps on the real runtime

1 run(s) of rounds of 100 tasks that each sleep 5 ms from the same turn: 0 of 50 rounds woke in a different order than they started.

## Conditions

```json
{
  "started_utc": "2026-12-20T01:34:04+00:00",
  "profile": "smoke",
  "settings": {
    "sizes": [
      64,
      65536,
      1048576
    ],
    "throughput_sizes": [
      64,
      65536
    ],
    "repeats": 1,
    "rate": 100,
    "count": 200,
    "warmup": 20,
    "flood_count": 2000,
    "stage_bytes": 8388608,
    "micro_batches": 20,
    "settle_load": null
  },
  "rmw": "rmw_fastrtps_cpp",
  "fastdds_builtin_transports": "SHM",
  "fastdds_default_profiles_file": null,
  "pubcall_udp_env": {
    "FASTDDS_BUILTIN_TRANSPORTS": "UDPv4",
    "ROS_AUTOMATIC_DISCOVERY_RANGE": "LOCALHOST"
  },
  "stall_env": {
    "FASTDDS_DEFAULT_PROFILES_FILE": "/home/oedo/rclemel-bn17/bench/stall_profile.xml"
  },
  "ros_domain_id": "66",
  "ros_distro": "lyrical",
  "qos": "reliable, volatile, keep_last 16 (pubcall: keep_last 10; stall: keep_all)",
  "pinning": null,
  "suspend_pinning": {
    "pub": "2",
    "sub": "4"
  },
  "micro_cpu": "2",
  "cpu": "13th Gen Intel(R) Core(TM) i7-13800H",
  "nproc": 20,
  "kernel": "6.18.33.2-microsoft-standard-WSL2",
  "loadavg_start": [
    2.7,
    2.45,
    1.81
  ],
  "mem_available_kb": 30329520,
  "git": "7a3c8ef50866791914afbe5b7aaede2b0a96572c",
  "emela": "emela 0.29.1+2ab6892",
  "emela_cc": "native build of ./run.sh build: cc -O2 (emela 0.29.1 default) plus EMELA_CC_EXTRA=''",
  "rclcpp_build": "CMake Release (-O3 -DNDEBUG)",
  "python": "3.14.4",
  "skipped": {
    "rclrs": "not installed: the WSL machine has no Rust toolchain, and ros2_rust (colcon-ros-cargo, rosidl_generator_rs, message crates) would have to be built from source against Lyrical (bench/README.md)"
  }
}
```

## Graphs

![rtt_p50.png](rtt_p50.png)
![rtt_p99.png](rtt_p99.png)
![oneway_p50.png](oneway_p50.png)
![throughput_mibs.png](throughput_mibs.png)
![rtt_cpu.png](rtt_cpu.png)
