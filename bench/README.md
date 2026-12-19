# Benchmark: rclemel against rclcpp and rclpy

This suite measures latency, throughput, CPU and memory of rclemel's three ways to run a node
(`Rcl(executor: Events)`, `Rcl(executor: WaitSet)` and C-driven mode) next to rclcpp, the baseline,
and rclpy. It also splits the publish path into its layers. Issue #17 asked for it.

```sh
bench/run.sh full      # quiet machine: builds everything, runs the matrix, writes the report
bench/run.sh smoke     # a few minutes: proves the harness works; its numbers are not results
```

`run.sh` builds the Emela program (`./run.sh build`), the rclcpp program (CMake, Release) and a venv
with matplotlib. It then runs `bench/run.py` under `flock /tmp/rclemel-heavy.lock` (`BENCH_LOCK`
overrides the path) and `bench/report.py`. The output goes to `bench/results/<time>-<profile>/`:
`report.md`, the graphs, `cells.jsonl` (one line per cell, raw samples included), `conditions.json`
and the stderr of every process. Arguments after the profile go to `run.py`, for example
`--pin`, `--repeats 3`, `--sizes 64,65536` or `--scenarios rtt`.

## What is measured

Every program uses `std_msgs/msg/UInt8MultiArray` with an empty layout, reliable, volatile, keep
last 16. The first 16 bytes of `data` carry a sequence number and a send time from
CLOCK_MONOTONIC. The size of a cell is the length of `data`, from 16 B to 4 MiB.

| Scenario | Programs | Numbers |
|---|---|---|
| `rtt` | rclcpp `bench ping` sends at a fixed rate through an echo node and times each reply | round-trip p50, p99, max; losses; CPU and RSS of the echo node |
| `oneway` | publisher and subscriber of the same implementation, fixed rate | one-way p50, p99, max (receive after decode minus stamp before encode); CPU of both |
| `throughput` | the same pair, publisher back to back | received messages/s and MiB/s, losses, CPU |
| `stages` | rclcpp `bench stages` and `main bench publish_cost`, each with a matched sink | ns per publish at each layer (below) |

The round trip uses one measuring program for every implementation, as Apex.AI's
`performance_test` does: only the echo node changes between columns, so differences between them
are differences between echo nodes. The echo nodes form a ladder, each adding one layer to the one
before:

| Echo node | Command | Adds |
|---|---|---|
| `rcl` | `bench rcl_echo` | rcl serialized take and publish in an `rcl_wait` loop (the floor) |
| `rclcpp_raw` | `bench echo_raw` | the rclcpp executor (generic subscription and publisher) |
| `rclcpp` | `bench echo` | rclcpp deserialization and serialization |
| `rclpy` | `bench_py.py echo` | rclpy instead of rclcpp |
| `driven_raw` | `main driven bench_echo_raw` | over `rcl`: one Emela launch per message and the reply format |
| `driven` | `main driven bench_echo` | Emela decode and encode |
| `events` | `main bench echo events` | Emela's scheduler, rmw callbacks waking a task |
| `waitset` | `main bench echo ws` | a wait-set thread instead of rmw callbacks |

`stages` splits one publish: rclcpp's serializer alone, rclcpp's typed `publish`,
`rcl_publish_serialized_message` and `rmw_publish_serialized_message` in one process, then Emela's
`Message.encode`, `decode` and `publish` in another. The report subtracts them: rmw is the DDS
write, rcl is rcl minus rmw, and the boundary (Emela's call into the C shim and any copy there) is
Emela's publish minus its encode minus rcl's publish. The last subtraction crosses processes, so the
report marks it inferred.

## How to read a result

- A cell is one scenario, implementation, size and repeat. A repeat runs the cells of one scenario
  and size back to back, in an implementation order rotated each time, so drift favours none.
- Tables show the median over repeats of each repeat's statistic, with the range over repeats.
  A difference smaller than that range is no measurable difference.
- Every cell records the load average before and after it. The report labels itself PRELIMINARY,
  NOISY unless the profile is `full` and the 1-minute load stayed below 1.0.
- Losses, undecodable or wrong-size messages, duplicates, non-zero exits and hangs are counted in
  each cell and listed under Errors. A latency is only meaningful when its losses are 0.
- CPU is percent of one core from `/proc/<pid>/stat` between the measured window's start and end.
  Memory is VmRSS at the end (VmHWM is in `cells.jsonl`).

## Conditions

`conditions.json` records the RMW (`rmw_fastrtps_cpp`, the only one installed),
`FASTDDS_BUILTIN_TRANSPORTS` (SHM by default, as on this WSL machine UDP discovery does not work),
the domain (`ROS_DOMAIN_ID`, 69 by default), CPU pinning, CPU model, kernel, load, git commit, the
emela version and the compiler flags. Emela's native build compiles with `cc -O2`; the rclcpp
program is a CMake Release build (`-O3`). `--pin` puts the program under test on CPUs 2,3 and the
measuring program on 4,5 with `taskset`.

## Not included

- rclrs. The WSL machine has no Rust toolchain. Installing one is user-local (rustup), but rclrs
  also needs ros2_rust's colcon plugins (colcon-cargo, colcon-ros-cargo), `rosidl_generator_rs`
  and generated message crates, none of which are in /opt/ros/lyrical, so all of it would be built
  from source against Lyrical in a separate workspace. That is a bigger change to the machine than
  the issue allows, so it is left out. A Rust echo node that
  follows the ladder's protocol (`bench/ping` to `bench/pong`, the QoS above) is all it takes to
  add it to `ECHO` in `run.py`.
- Apex.AI `performance_test` itself is not installed for Lyrical. The method here follows it
  (fixed rate, stamped samples, warmup dropped, CPU and RSS of the process under test), but
  the numbers are not interchangeable with its output.
- Services, the receive path split into layers, and zero-copy (#15).
