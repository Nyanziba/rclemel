# Real time: allocation, thread policy and jitter of a 500 Hz loop

Issue #44. This note measures where one control period allocates memory, whether thread priority and
CPU affinity can be put on the Emela runtime thread and the DDS threads, and how much a 500 Hz loop
jitters on rclemel's three ways of running (Events, WaitSet, C-driven) against rclcpp. Every number
here was measured on one WSL 2 machine that about 20 agents share. Timing numbers are noisy, and the
section on WSL says which findings would differ on a real-time Linux host.

## 要約（日本語）

- **割り当て。** 2 ms ごとに固定の Twist を 1 つ出す周期で、Emela の runtime のスレッドは 1 周期に
  malloc・calloc・realloc を 41 回（Events）、44 回（WaitSet）呼んでいた（測定）。27 回は CDR の
  encode まわり（`Rcl.Cdr.Writer` がスカラーごとに `Bytes` を作る 24 回と、その解放の 3 回）。
  これを直す PR #69 で 15 回・18 回に減った。残り 14 回は Emela の runtime（suspend の frame・resume、
  task、event loop の登録、poll の配列）で、runtime 側の提案に回す。shim の publish は malloc・
  calloc・realloc とも 0 回。rclcpp は SingleThreadedExecutor で 7 回（rmw_wait）、EventsExecutor で
  executor のスレッドは 0 回。C-driven は 56 回（内訳はおおよそ）。
- **優先度と CPU の固定。** CPU の固定は一般ユーザーでもできる。SCHED_FIFO は `ulimit -r` が 0
  なので一般ユーザーでは EPERM。root が `prlimit --rtprio` で上限を上げればプロセス自身で付けられ、
  Fast DDS のスレッドも XML の `thread_settings` で FIFO になった（SHM の受信スレッドは別の設定で、
  今回は未確認）。ただしこの WSL では FIFO にしても p99・p99.9 は変わらなかった。遅れの原因は
  guest の scheduler ではなく、Hyper-V の vCPU の割り当てと推測（未測定）。実機の PREEMPT_RT で
  測り直すのが次の一歩。
- **ジッタ。** 5 回測った回（負荷 3〜7）での起床の遅れの中央値は Events 84 µs、C-driven 118 µs、
  rclcpp 176 µs、WaitSet 233 µs。rclcpp EventsExecutor（170 µs）は時刻を取る位置がスレッドの
  受け渡しの前なので、起床の列は比べられない（応答の列で比べる）。共有機なので数字は荒い。
  別の静かな回（3 回ずつ。この回の中だけで比べる）では、timer slack を 1 ns にすると rclcpp の
  中央値が 139 → 89 µs になり、Events は変わらなかった。Events は timerfd で起き、slack（既定
  50 µs）を受けないと考えられる。C-driven と WaitSet も rcl_wait で待つので同じ理由で遅れ、
  WaitSet はさらにスレッドを 1 つ経由すると推測（どちらも slack を変えては測っていない）。
  p99・p99.9 はどの形も 220〜630 µs で重なり、rclemel の書き方では決まっていない。
- **提案（Emela の runtime）。** frame・task・登録の free list、poll 配列の使い回し、境目の
  `Bytes` を借りる形、割り当てを数える実時間モード。**提案（rclemel）。** runtime スレッドへの
  優先度・CPU の指定を `Rcl` の起動後に付ける API、Fast DDS の XML の例、`mlockall` と malloc の
  trim 抑止。shim の keepalive の登録を Events の timer で省く変更は、shutdown との競合を避ける
  書き方なら可能で、選択肢として残す。

## How it was measured

The loop is `src/examples/rt_loop.emel`: a `Timer` of 2 ms, and on each tick one `publish` of a
fixed `Twist` (52 bytes of CDR), 10000 ticks. `src/examples/rt_probe.c` stores one row per tick in a
static table and writes it at exit, so recording neither allocates nor does I/O in the loop:

- due: `TimerEvent.expected_ns` (rcl's `expected_call_time`)
- ran: `TimerEvent.actual_ns` (rcl's `actual_call_time`, when `rcl_timer_call_with_info` ran)
- done: `CLOCK_MONOTONIC` after `publish` returned

Wake latency is ran minus due. Response is done minus due. Both clocks are `CLOCK_MONOTONIC`, the
clock of rcl's steady timers. The first 500 ticks are left out as warmup.

The other variants record the same three times:

| Variant | Program |
|---|---|
| events | `main rt_loop` (`Rcl(executor: Events)`: the timer is a timerfd on the runtime's poll) |
| ws | `main rt_loop ws` (`Rcl(executor: WaitSet)`: a C thread in `rcl_wait` wakes the runtime) |
| driven | `main driven turtle` on `feat/c-driven`, timer set to 2 ms, `rcl_timer_call` changed to `rcl_timer_call_with_info` and a row recorded after the reply is published. The handler decodes the latest `Pose` (published at 50 Hz by `rclcpp_loop seed`) and encodes a `Twist`, so it does a little more work per tick than the others |
| cpp | `tools/rt/rclcpp_loop loop`: `create_wall_timer(2ms)` with a `TimerInfo` callback, `SingleThreadedExecutor` |
| cppev | `tools/rt/rclcpp_loop loop events`: the same on `rclcpp::experimental::executors::EventsExecutor` |

Machine: WSL 2 on Windows, kernel 6.18.33.2-microsoft-standard-WSL2 (`PREEMPT_DYNAMIC`, not
`PREEMPT_RT`), 20 vCPUs, 31 GB, ROS 2 Lyrical with rmw_fastrtps_cpp (Fast DDS 3.6.3),
`FASTDDS_BUILTIN_TRANSPORTS=SHM`, `ROS_DOMAIN_ID=60`, Emela 0.29.1 (`cc -O2`). Every measurement ran
under `~/bin/rclemel-exclusive` (no other rclemel run at the same time), but other work on the
machine was not stopped: the load average was 3 to 7 during the runs.

To run it again:

```sh
EMELA_CC_EXTRA="-g" ./run.sh build
gcc -O2 -shared -fPIC -o alloc_count.so tools/rt/alloc_count.c -ldl
RCLEM_RT_OUT=rows.txt target/emela/native/main rt_loop           # or: rt_loop ws
python3 tools/rt/analyze.py events rows.txt
LD_PRELOAD=$PWD/alloc_count.so RT_ALLOC_OUT=alloc.txt target/emela/native/main rt_loop
python3 tools/rt/alloc_report.py alloc.txt 3
```

The matrix ran each variant's command (the table above) with `RCLEM_RT_OUT=rows_<variant>_<rep>.txt`,
five repetitions with the order rotated, and `python3 tools/rt/matrix.py <dir>` made the table. The
`driven` rows came from a local, uncommitted change to `feat/c-driven` (described in the table above),
because that branch has no recorder.

These tools are small on purpose. Once the benchmark suite of #17 is on main, the loop and the
recorder belong there as one more scenario.

## Allocation per period

`tools/rt/alloc_count.c` is an `LD_PRELOAD` that wraps `malloc`, `calloc`, `realloc` and `free`. It
counts between the 1000th and the 6000th call of `rcl_publish_serialized_message` (or `rcl_publish`
for rclcpp), so the window is exactly 5000 periods of steady state, and it splits the counts into
the thread that publishes and all other threads. On the publishing thread it keeps a backtrace of
each allocation; `tools/rt/alloc_report.py` symbolizes them with `addr2line` against a `-g` build.

Allocations per period (malloc + calloc + realloc), measured, one run each over 5000 periods. On
the publishing thread the counts are whole numbers per period in every run (the loop does the same
work each period), so a single run is enough. The counter does not wrap `posix_memalign`,
`aligned_alloc` or `memalign`, so "no allocation" below means no malloc, calloc or realloc.

| Variant | Publishing thread | Other threads | Bytes per period (publishing thread) |
|---|---|---|---|
| events, before #69 | 41 | 0 | 2049 |
| events, with #69 | 15 | 0 | 945 |
| ws, before #69 | 44 | 9 | 2224 |
| ws, with #69 | 18 | 9 | 1120 |
| driven (`feat/c-driven`, without #69) | 56 | 0.2 | 3785 |
| cpp (SingleThreadedExecutor) | 7 | 0 | 536 |
| cppev (EventsExecutor) | 0 | 3 | 0 |

Where the 41 of `events` went, before #69:

| Count | Where | Owner |
|---|---|---|
| 24 | `Twist`'s encode: `Rcl.Cdr.Writer` made a `Bytes` per scalar, `Bytes.concat` grew a buffer | rclemel, fixed by #69 |
| 3 | `em_drop` inside `publish`, releasing the parts of the encoding (counted with the encode as "27" elsewhere) | rclemel, gone with #69 |
| 5 | `em_rt_alloc`: frames of suspended state machines (the loop's closure, `Timer.tick`'s loop, `Rcl.wait`) | Emela runtime |
| 2 | `em_resume_new`: the resume of each suspension | Emela runtime |
| 2 | `em_alloc` of objects too large for the size-class bins, in the same state machines | Emela runtime |
| 1 | `em_task_new` in `rclem_slot_park` | Emela runtime |
| 2 | `em_register`: the keepalive `em_after` and the timerfd's `em_on_readable` | Emela runtime (registered by the shim) |
| 2 | `em_loop_turn`: `pfds` and `seqs`, malloc'd on every turn of the event loop | Emela runtime |

With #69, `Twist`'s encode makes one allocation (the final `Bytes`), and the 14 others are all the
runtime's. `WaitSet` makes 3 more on the runtime thread (a second task, resume and frame per
period: the chains show 2 `em_task_new` and 2 `em_resume_new` instead of 1). Its other threads make
9 per period; the counter keeps no backtraces off the publishing thread, so that these are the wait
thread inside `rcl_wait` is inferred, not measured. The shim's `rclem_slot_publish` makes no
malloc, calloc or realloc: rmw reads the buffer that Emela passes, and nothing on Fast DDS's SHM
path allocates on the publishing thread.

`driven` makes 56 per period. From the symbolized chains, roughly (the groups add to 55): 27 in `Twist`'s encode (which #69
removes; not measured on that branch), 7 in `Pose`'s decode (`Rcl.Cdr.Reader` slices a `Bytes` per
field), 11 in building and framing the reply (`Driven.send`, `Driven.reply`), 7 for the launch of
each call (fiber, run queue, frame, the exported `Bytes`), 3 in `rmw_wait`.

The rclcpp numbers say what is reachable. `SingleThreadedExecutor` allocates 6 times per period in
`rmw_fastrtps_shared_cpp::__rmw_wait` and once for the `rcl_timer_call_info_t` of the `TimerInfo`
callback. `EventsExecutor` makes no malloc on its thread; other threads make 3 per period (which
thread was not recorded; the timer manager thread is the likely one).

Emela objects per period, measured with the runtime's own counter (`-DEMELA_ALLOC_STATS`, whole run
of 10000 periods divided by 10000, before #69): 248, the largest being `cons` 175, `String` 20, `Some` 14,
`Twist` encode closures 12, `List.map` 12, `Writer` 7, `Rcl.Timer` 2, `resume` 2, `TimerEvent` 1.
Fixed-size objects come from size-class bins (a pop, no malloc) once the loop is warm, which is why
248 objects cost 41 mallocs. #69 moves work from `Bytes` (malloc) to `cons` (binned): more objects,
fewer mallocs. The bins are not a real-time allocator either (they grow by malloc when empty), but
in a steady loop they stop growing.

Minor page faults on the publishing thread are 0.088 per period in every variant except `cppev`
(0.006). The source was not identified. A guess: glibc returning freed memory to the kernel (trim)
and faulting it back in, which only happens to threads that free.

### Proposals for the Emela runtime

Each removes allocations that every suspending loop pays, whatever its node code does.

1. **Free lists for runtime records.** `em_htask` (`em_task_new`), `em_reg` (`em_register`) and the
   state-machine frames (`em_rt_alloc`, `em_resume_new`) are fixed sizes per call site. A free list
   per size, like the object bins, makes them pops. Removes 10 of the 14.
2. **Keep the poll arrays.** `em_loop_turn` mallocs `pfds` and `seqs` on every turn; a vector that
   only grows removes 2 per turn, and a turn happens at least once per period.
3. **Borrowed `Bytes` at the boundary.** A host function that returns `em_bytes` hands over a malloc'd
   buffer that the runtime copies and frees, so a subscription take costs the shim's buffer, the
   runtime's copy and a free. A way to fill a runtime-owned buffer, or to keep the host's buffer,
   removes one allocation and one copy per message. (From the code; the loop here does not take.)
4. **A real-time mode for the allocator.** Preallocate the bins and frames at start and make a miss
   a counted event, so a test can assert "no malloc in the loop" instead of measuring it.

`tools/rt/alloc_count.c` is the check for each: the count per period should drop by the number given.

### Not changed in the shim

The keepalive `em_after` that `park_on` registers looks redundant for an Events timer, whose
`em_on_readable` also keeps the event loop alive, and dropping it would save one malloc per tick.
Dropping it alone is wrong: when the signal relay thread claims the task for shutdown at the moment
the timerfd fires, `timer_ready_cb` loses the CAS and returns without registering anything, and
until the relay thread's completion arrives nothing keeps the launch alive (rcl_shim.h, Keepalive).
Registering the keepalive only in that losing branch would close the window. That edits the wake
protocol, which several open branches touch, for one malloc that free lists in the runtime
(proposal 1) also remove, so it is left as an option rather than done here.

## Threads, priority and CPU affinity

The threads of `main rt_loop` (from `ps -L`, measured):

| Thread | What it is |
|---|---|
| `main` (TID = PID) | the Emela runtime thread: every fiber, the event loop, every `rclem_*` call |
| `main` (2 more; 3 under WaitSet) | unnamed threads, not identified one by one: the shim's signal relay thread is one of them, and the extra one under WaitSet is the shim's wait thread |
| `main-ust` (2) | LTTng-UST threads of ROS 2's tracing (`tracetools`) |
| `dds.ev.0`, `dds.asyn.0.*`, `dds.shm.*`, `dds.shm.wdog`, `dds.tls.*`, `dds.log` | Fast DDS: timed events, asynchronous writers, SHM reception per port, SHM watchdog, type lookup, log |

What can be set, and by whom (measured, as user `oedo` and from root on the same WSL):

| Setting | Unprivileged (`ulimit -r` = 0) | With `prlimit --rtprio=40` set by root on the process |
|---|---|---|
| CPU affinity of any own thread (`sched_setaffinity`, `taskset`) | yes | yes |
| SCHED_FIFO on the calling thread (`sched_setscheduler`) | EPERM | yes, priority up to 40 |
| Fast DDS threads through the XML profile's `thread_settings` (`scheduling_policy` 1, `priority` 30, `affinity` mask) | Fast DDS logs `Problem to set scheduler ... Operation not permitted` and the threads stay SCHED_OTHER | `dds.ev.0` (`timed_events_thread`) and `dds.asyn.0.*` (`builtin_controllers_sender_thread`) become FF 30 on the given CPU |
| From outside, by TID (`chrt -p`, `taskset -p`) | affinity only | n/a (root) |

`builtin_transports_reception_threads` did not reach the `dds.shm.*` reception threads with
`FASTDDS_BUILTIN_TRANSPORTS=SHM`. They are configured on the SHM transport descriptor
(`default_reception_threads`, `reception_threads`), which a profile for a robot would declare
explicitly; that was not tried here.

Two facts decide where rclemel applies a policy:

- A thread inherits its creator's policy and CPU mask. The runtime thread creates rcl's context, so a
  FIFO priority set on it before `rcl_init` spreads to every Fast DDS thread and to the shim's
  threads. Set it after `Rcl`'s init has started the context, or give each thread its own.
- The Emela runtime has one thread, and every task of the program runs on it. A priority on it is a
  priority for all the node's tasks at once, not per callback (#26 is about order inside the thread).

### Proposal for rclemel

1. `Rcl(executor:, thread: ThreadPolicy)` (or a separate `Realtime(priority:, cpus:)` handler that
   requires `Rcl`), applied at the end of `Rcl`'s init to the runtime thread only:
   `sched_setscheduler(SCHED_FIFO)`, `sched_setaffinity`, `mlockall(MCL_CURRENT | MCL_FUTURE)`, and
   `mallopt(M_TRIM_THRESHOLD)` / `M_MMAP_THRESHOLD` so freed memory is not returned and faulted back.
   A refusal (EPERM) is an `RclError` at init, not a silent fallback: a real-time node that runs
   without its priority should fail loudly.
2. The shim's wait thread and signal relay thread get explicit attributes (`pthread_attr_setschedpolicy`
   with `PTHREAD_EXPLICIT_SCHED`, SCHED_OTHER for the relay; the wait thread follows the runtime
   thread's policy, because under WaitSet it is on the wake path).
3. DDS threads stay Fast DDS's business: rclemel documents an XML profile (timed events, async
   writers, the SHM transport's reception threads) and passes `FASTDDS_DEFAULT_PROFILES_FILE`
   through. Putting them in the API would tie rclemel to one RMW.
4. On the host: an rtprio limit (`limits.d`) or `CAP_SYS_NICE` for the user that runs the node.

## Jitter

Wake latency and response in microseconds, measured. Each cell is the median over 5 runs of
10000 ticks (500 warmup ticks left out), with the range over the runs in parentheses. The order of
the variants was rotated in each repetition (`tools/rt/matrix.py` rolls them up). Noisy: other
agents' work ran on the machine (load average 3.4 to 7.1).

| Variant | wake p50 | wake p99 | wake p99.9 | wake max | resp p50 | resp p99 | resp p99.9 | resp max |
|---|---|---|---|---|---|---|---|---|
| events | 84 (73-143) | 320 (174-329) | 387 (274-447) | 761 (611-1776) | 118 (105-168) | 363 (222-370) | 437 (348-534) | 780 (637-1947) |
| ws | 233 (187-238) | 455 (285-483) | 575 (371-632) | 1290 (852-3277) | 249 (217-263) | 492 (324-530) | 606 (414-676) | 1323 (885-3330) |
| driven | 118 (108-198) | 225 (202-394) | 391 (325-552) | 1790 (765-1944) | 156 (144-219) | 276 (258-458) | 456 (381-644) | 1821 (892-1988) |
| cpp | 176 (98-185) | 391 (249-419) | 484 (326-535) | 1085 (747-2073) | 202 (112-218) | 422 (265-460) | 513 (350-619) | 1117 (773-2082) |
| cppev | 170 (110-198) | 366 (191-373) | 498 (308-569) | 1188 (566-3925) | 259 (165-276) | 468 (297-513) | 678 (433-709) | 1307 (648-4019) |

No variant missed a period, except `cpp` (1 in one run) and `cppev` (2 in one run).

What the numbers say:

- **Medians.** `events` wakes earliest. Its timer is a timerfd on the runtime's own `poll`. `cpp`,
  `cppev`, `driven` and `ws` wait in `rcl_wait` (or rclcpp's timer manager), whose timeout goes
  through a futex or condition variable. Those timeouts get the thread's timer slack, 50 µs by
  default for SCHED_OTHER threads. The second table checks this: setting the slack to 1 ns
  (`tools/rt/timerslack.so`) moves `cpp`'s median from 139 to 89 µs and leaves `events` where it
  was. `ws` is 149 µs behind `events`. If slack accounts for about 50 µs of that, as it does for
  `cpp`, the rest (about 100 µs) fits a second thread wake-up per tick: the wait thread wakes, then
  wakes the runtime thread through the event loop's pipe. Inferred; `ws` was not run with Slack.
- **`cppev` is not like for like.** rclcpp's EventsExecutor calls the timer (and so takes
  `actual_call_time`) on its timer manager thread before handing the event to the executor thread,
  as far as we recall rclcpp's source (not checked here). Its wake column then stops before a thread
  hop that the others include; its response column (publish returned) is the comparable one.
- **Tails.** At p99 and p99.9 the variants overlap within their ranges (about 220 to 630 µs), except
  that `ws` is the highest. The tail is not set by rclemel's code: rclcpp's is the same size.
- **Allocation.** #69 removes 26 mallocs per period from `events`, on the order of a microsecond of work
  (a guess from typical glibc costs, not measured). That is below the run-to-run spread here, and it was not measured as a jitter change. Its value is the
  worst case: a malloc that falls through to `brk`, `mmap` or a page fault is the kind of stall a
  real-time loop cannot bound, and the number of such calls is what the count measures.

Policies, measured in a second session: 3 runs of each, rotated, load average 0.2 to 1.4 (quieter
than the table above, so compare only within this table). As root on the running process:
`Fifo` is `chrt -f -p 50` and `taskset -p -c 4` on the runtime thread only; `FifoAll` is
`chrt -a -f -p 50` on every thread. `Slack` is not a policy change from outside: the program is
started with `tools/rt/timerslack.so` preloaded, which sets the timer slack to 1 ns for its threads.

| Variant | wake p50 | wake p99 | wake p99.9 | wake max |
|---|---|---|---|---|
| events | 83 (81-84) | 299 (289-335) | 442 (429-510) | 844 (590-1538) |
| events, Slack | 90 (78-167) | 333 (286-342) | 453 (403-465) | 1157 (581-1330) |
| events, Fifo (runtime thread, CPU 4) | 63 (59-167) | 325 (286-341) | 445 (441-453) | 2042 (1458-3559) |
| events, FifoAll | 98 (78-163) | 351 (289-353) | 471 (434-498) | 1447 (584-2545) |
| cpp | 139 (128-147) | 360 (337-395) | 448 (447-489) | 781 (542-1455) |
| cpp, Slack | 89 (74-104) | 321 (293-338) | 440 (387-611) | 927 (752-1337) |
| cpp, FifoAll | 95 (77-181) | 355 (284-371) | 491 (432-581) | 806 (678-2513) |

- **Timer slack** explains rclcpp's extra ~50 µs at the median (a SCHED_FIFO thread has no slack,
  which is why `cpp, FifoAll` gains the same). It does not touch `events`.
- **SCHED_FIFO** did not make a measurable difference at p99 or p99.9 on this machine, for either
  library. The tails stay at 300 to 500 µs with FIFO on, and the maxima get no better. The guest's
  scheduler was not what delayed those ticks. A guess, not measured: the delay is the host
  scheduling the vCPU (Hyper-V), which no guest policy controls. On a native `PREEMPT_RT` kernel
  the same experiment is expected to separate the variants; it is the first thing to repeat on the
  robot's computer.
- The floor of about 60 to 90 µs at the median, with FIFO and no slack, is also large for Linux. A
  guess, not measured: waking an idle vCPU costs a hypervisor exit.

## What is specific to WSL

- Hyper-V schedules the vCPUs. A SCHED_FIFO thread in the guest is first in the guest, but the host
  can still preempt the whole vCPU, so FIFO does not bound the worst case here as it would on bare
  metal.
- The kernel is `PREEMPT_DYNAMIC`, not `PREEMPT_RT`, and `sched_rt_runtime_us` is 950000: FIFO
  threads are throttled after 950 ms of every second.
- `ulimit -r` is 0 for the default user, and there is no `/etc/security/limits.d` entry for rtprio.
  On a robot this is one line of configuration (or `CAP_SYS_NICE`), not a code change.
- Wake latencies of about 100 µs at the median are large for Linux on bare metal, where tens of
  microseconds are usual. The ordering of the variants is the finding here, not the absolute values.
