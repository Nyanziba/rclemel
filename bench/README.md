# Benchmark: rclemel against rclcpp and rclpy

This suite measures latency, throughput, CPU and memory of rclemel's three ways to run a node
(`Rcl(executor: Events)`, `Rcl(executor: WaitSet)` and C-driven mode) next to rclcpp, the baseline,
and rclpy. It also splits the publish path into its layers. Issue #17 asked for it.

```sh
bench/run.sh full      # quiet machine: builds everything, runs the matrix, writes the report
bench/run.sh smoke     # a few minutes: proves the harness works; its numbers are not results
```

`run.sh` builds the Emela program (`./run.sh build`), the rclcpp program (CMake, Release) and a venv
with matplotlib. It then runs `bench/run.py` through `~/bin/rclemel-exclusive`, which waits until no other run is
on the machine (`BENCH_RUNNER` names another wrapper; empty runs it directly), and `bench/report.py`. The output goes to `bench/results/<time>-<profile>/`:
`report.md`, the graphs, `cells.jsonl` (one line per cell, raw samples included), `conditions.json`
and the stderr of every process. Arguments after the profile go to `run.py`, for example
`--pin`, `--repeats 3`, `--sizes 64,65536` or `--scenarios rtt,micro`.

## What is measured

Every program uses `std_msgs/msg/UInt8MultiArray` with an empty layout, reliable, volatile, keep
last 16. The first 16 bytes of `data` carry a sequence number and a send time from
CLOCK_MONOTONIC. The size of a cell is the length of `data`, from 16 B to 4 MiB.

| Scenario | Programs | Numbers |
|---|---|---|
| `rtt` | rclcpp `bench ping` sends at a fixed rate through an echo node and times each reply | round-trip p50, p99, max; losses; CPU and RSS of the echo node |
| `oneway` | publisher and subscriber of the same implementation, fixed rate | one-way p50, p99, max (receive after decode minus stamp before encode); losses; CPU of both |
| `throughput` | the same pair, publisher back to back | sent and received messages/s, MiB/s, losses, CPU |
| `stages` | rclcpp `bench stages` and `main bench publish_cost`, each with a matched sink | ns per publish at each layer (below) |
| `pubcall_shm`, `pubcall_udp`, `stall` | rclcpp `bench pubcall`: the time of each `rcl_publish_serialized_message` | median, p99, max, refused calls (#48, below) |
| `suspend_1khz`, `suspend_flood` | Events publisher and subscriber; `publish` direct (V0) or behind a `suspend fn` (V1), 100 B and 64 KiB | one-way latency, sent rate, publisher CPU per message (#48) |
| `micro` | `main bench micro v0..v3`, null ports, pinned to CPU 2, batches of 10,000 | ns per publish, objects allocated per publish, max RSS (#48) |
| `fifo` | `main bench fifo`: rounds of 100 tasks sleeping 5 ms from the same turn | rounds that woke out of start order (#48) |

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
`Message.encode` and `publish` in another, each side in five interleaved rounds with the median
round kept. The report subtracts them: rmw is the DDS write, rcl is rcl minus rmw, and the boundary
(Emela's call into the C shim and any copy there) is Emela's publish minus its encode minus rcl's
publish. The last subtraction crosses processes, so the report marks it inferred. `main bench codec
<size> <iters>` times encode and decode alone.

## #48: sender-side waiting and `suspend fn publish`

`docs/design/decision-suspend-publish.md` (PR #51) lists what #17 must measure to settle #48, and
the user decided those measurements settle it. The suite runs all four:

1. `pubcall_shm` and `pubcall_udp` time each `rcl_publish_serialized_message`, the call the C shim
   makes, at KEEP_LAST 10, 100 B and 64 KiB, 1 kHz, to a matched subscriber. The UDP cell sets
   `FASTDDS_BUILTIN_TRANSPORTS=UDPv4` and `ROS_AUTOMATIC_DISCOVERY_RANGE=LOCALHOST`. On the WSL
   machine no UDP setting discovers the peer (measured: builtin UDPv4 alone, with localhost range,
   and an XML profile with a loopback initial peer all ended "no subscriber matched in 10 s"), so
   that cell fails there and needs another machine.
2. `stall` does the same with KEEP_ALL and `max_samples` 16 on both sides (`bench/stall_profile.xml`)
   against a reader that never takes. Calls near 100 ms that rcl refuses are the stall; a cell
   without them did not reproduce it, and the report says so.
3. V0 against V1. The micro case (`src/bench/suspend.emel`) calls `publish` through two effects
   shaped like `Publish[M]` and `Port`, with a port that passes the bytes to a C function that adds
   them up and counts its calls: V0 is `fn` all the way down, V1 makes both operations `suspend fn`
   resumed on the spot, V2 adds a pass-through port layer, V3 adds a layer that starts one
   background task per message and is timed until the port has seen every publish. The end-to-end
   case runs the Events talker and listener, each pinned to one CPU, with `publish` called directly
   (V0) or through `Send`, one `suspend fn` resumed on the spot over the real publisher (V1).
4. `fifo` checks whether the real runtime wakes tasks whose sleeps end together in start order.

The micro case counts objects allocated per publish on a second build,
`target/emela/native-alloc/main`, compiled with `-DEMELA_ALLOC_STATS`: its runtime prints its
allocation counts at exit, and the count of a run of one batch is subtracted from that of all
batches. Timing uses the normal build. Gaps against the document: live objects before and after are
not reported (objects allocated per publish answer its rule instead); and the end-to-end V1 has one
suspending layer, because making the port's `publish` suspend would change `Port` in the library.

## How to read a result

- A cell is one scenario, implementation, size and repeat. A repeat runs the cells of one scenario
  and size back to back, in an implementation order rotated each time, so drift favours none.
- Tables show the median over repeats of each repeat's statistic, with the range over repeats.
  A difference smaller than that range is no measurable difference.
- Every cell records the load average before and after it. The `full` profile waits up to 2 minutes
  before each cell for the 1-minute load to drop to 1.0 or less. The report labels itself
  PRELIMINARY, NOISY unless the profile is `full` and the load before every cell was at most 1.0.
- Errors, at the top of the report, list per cell: a missing result, a non-zero exit, a process
  killed after SIGINT, wrong-size, undecodable or duplicated messages, publishes or rcl calls that
  failed (except in `stall`, where they are the measurement), a `stages` side whose sink took
  fewer than half of the timed publishes (the Emela side cannot ask rcl whether its publisher is
  matched, so this is the check), and a micro run whose port or counting runs did not see every
  publish. Subscribers record every sequence
  number, and the report counts each once, so a duplicate cannot hide a loss. A latency is only
  meaningful when its losses are 0.
- A subscriber stops after its count or at SIGINT, which `run.py` sends a few seconds after the
  publisher's result.
- CPU of an echo node is percent of one core from ping's first measured send to its last, from the
  run time in `/proc/<pid>/task/*/schedstat` (threads that end inside the window are not counted).
  Publishers and subscribers measure their own CPU with CLOCK_PROCESS_CPUTIME_ID, from the first to
  the last measured message, and print it with their RSS.

## Conditions

`conditions.json` records the RMW (`rmw_fastrtps_cpp`, the only one installed),
`FASTDDS_BUILTIN_TRANSPORTS` (SHM by default, as on this WSL machine UDP discovery does not work),
the domain (`ROS_DOMAIN_ID`, 69 by default), CPU pinning, CPU model, kernel, load, git commit, the
emela version and the compiler flags. Emela's native build compiles with `cc -O2`; the rclcpp
program is a CMake Release build (`-O3`). `--pin` puts the program under test on CPUs 2,3 and the
measuring program on 4,5 with `taskset`. The `suspend_*` cells always pin, one CPU per process
(publisher 2, subscriber 4), and `micro` always runs on CPU 2.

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
