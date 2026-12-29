# Plugin mode: a C++ host loads Emela through pluginlib

Issue #30 asks whether a Nav2 plugin can be written in Emela: a thin C++ class derives from the
plugin base class, pluginlib loads it, and its body calls an Emela fn. This page answers the three
questions the issue lists first, with what was built and measured on emela 0.29.1, ROS 2 Lyrical,
on the WSL machine (20 cores).

## 日本語の要約

- **.so にできるか**: できる。コンパイラは変えない。`EMELA_CC_ARGS` に `-shared -fPIC` と
  `-Wl,--version-script=plugin_host/exports.map` を足して `emela build` すると、出力の `main`
  がそのまま共有ライブラリになる。公開するのは `rclemel_*` だけで、runtime の記号は外に出ない。
- **ホストのスレッドから呼べるか**: 呼べる。ただし 1 つの .so（= 1 つの runtime）に対して、
  呼ぶスレッドは 1 本、同時に 1 呼び出しに限る。runtime の状態はただの static 変数で、最初に
  呼んだスレッドに縛られる。鍵なしで 2 スレッドから同時に呼ぶと、15 回中 8 回は exit 101、
  7 回は SIGSEGV で、ホストのプロセスごと落ちた。`EmelaLibrary` は .so ごとに専用スレッドを
  1 本持ち、どのスレッドからの呼び出しもそこへ渡す。この形で 2 スレッド × 2000 回は誤り 0。
  .so を別名で 2 つ読めば runtime が 2 つになり、並列に動く。
- **1 回の重さ**: 起動だけなら p50 0.2 µs。重いのは CDR の decode で、経路の点 1 つあたり
  約 1.5 µs。点 100 で p50 0.19 ms、点 1000 で 1.7 ms（pluginlib 経由、直列化込み、5 回の中央値）。
  20〜100 Hz（10〜50 ms）の周期には十分に入る。10 万回呼んでも RSS は増えなかった。
- **Nav2**: この機械には入っていない（入れていない）。基底クラスを Nav2 main の
  `computeVelocityCommands` に合わせた小さな `rclemel_plugin_host::Controller` にして、
  pluginlib での読み込みまで確かめた。Nav2 で動かすのは次の段階。
- **注意**: Emela の defect（panic など）は `exit()` でホストのプロセスを終わらせる。
  Nav2 なら controller_server ごと落ちる。handler の失敗（`fails`）は 'e' の返事になり、
  C++ 側で例外になる。

## What was built

```text
src/rcl/plugin.emel            Rcl.Plugin: the entry adapter `rclemel_compute`
src/examples/follow_path.emel  a pure-pursuit follower, and hand-written PoseStamped / Path codecs
src/main.emel                  @entry(Plugin.compute) fn plugin_compute(pose, path) -> Twist
test/follow_path_test.emel     the adapter and the follower under `emela test`, no ROS
plugin_host/                   ament package: EmelaLibrary, the pluginlib class, the test host
plugin_smoke.sh                builds the .so and the package, runs the host
```

The adapter follows the shape of `Rcl.Driven` (docs/design/c-driven.md):

```emela
@export(c, "rclemel_compute")
pub fn compute[A: Message, B: Message, O: Message, E](
  app: fn(A, B) -> O fails E uses {}, a: Bytes, b: Bytes) -> Bytes
```

C prototype: `em_bytes rclemel_compute(const uint8_t *a, size_t a_len, const uint8_t *b, size_t b_len)`.
The reply is a tag byte and a body: `'o'` and the CDR of the answer, or `'e'` and UTF-8 text when
an input does not decode or the handler fails. Two empty inputs ask for the types: `'t'` and the
three type names. `EmelaController::configure` makes that call and refuses a library whose handler
takes or returns other types, so a mismatch fails at configure time and not on every cycle.

The C++ side serializes the ROS messages it is given with `rclcpp::Serialization` and deserializes
the Twist the same way. Emela decodes the same CDR it decodes from rmw in the other modes, so no
second format exists.

Run it:

```sh
./plugin_smoke.sh               # build the .so and plugin_host, run check and bench
ONLY=race ./plugin_smoke.sh     # the unlocked case, expected to crash
```

## 1. A shared library

`emela build --target native` compiles the emitted C, the runtime and the std C files in one `cc`
call with `-O2`, then appends `EMELA_CC_ARGS`. Adding `-shared -fPIC` there makes the output file
`main` a shared object. No compiler change and no `-Dmain=` are needed:

- `main` stays in the object but is local, as is every runtime symbol, because of the version
  script `{ global: rclemel_*; local: *; }`. `nm -D --defined-only` shows only the four
  `rclemel_*` exports.
- Hidden runtime symbols matter. Without them, two Emela libraries in one process would bind to
  one copy of `em_*`, and their runtimes would share state.
- The .so links the ROS libraries that `rcl_shim.c` needs, as the executable does. A ROS host has
  them loaded already.
- `EmelaLibrary` opens it with `RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE`. The runtime has no
  teardown (`em_exit` is for `main`), so the library is never unloaded.
- The first export call runs `em_start`. It sets `SIGPIPE` to `SIG_IGN` for the whole host
  process. ROS hosts usually do not care, but it is a side effect to know.

## 2. Threads

The runtime source (`emela_runtime.c` of 0.29.1) settles the question before any experiment:

- The running launch is `em_root_cur`, a plain static. `em_export_enter` checks it and exits with
  101 if a launch runs. The check and the set are not atomic.
- The arguments and the result of each export are statics of the emitted C
  (`e3_..._xa0_data`, `..._xr`), written before `em_run` and read after it.
- `em_start` records the calling thread as the runtime's thread, once (`em_started`). Host
  functions such as `em_after` abort on any other thread.
- Reference counts, the allocator lists and the constants are not atomic.

Spec 16.7.6 matches: a call during a launch on the same thread is a defect, a call from another
thread is unspecified.

Observed, with `emela_plugin_host <lib> race` (two threads call the bare export with no lock,
20000 calls each), 15 runs: 8 ended with `defect: exported function ... was called while Emela
code is running` (exit 101), 7 with SIGSEGV (exit 139). None survived.

So `EmelaLibrary` gives each loaded .so one thread that makes every export call. Callers on any
thread queue a job and wait for its result. Three consequences follow:

- **One instance per file, for the life of the process.** `dlopen` of the same path returns the
  same object, so two plugin instances naming one file share one runtime. `EmelaLibrary::open`
  keeps a registry by real path and never empties it. If it dropped the library when the last
  plugin went away, the next `configure` (Nav2 runs cleanup and configure again) would start a
  new thread against a runtime bound to the old one. For the same reason the plugin library
  itself links with `-z nodelete`: a host that destroys its `pluginlib::ClassLoader` must not
  unmap the code that thread runs, or forget the registry.
- **Calls take turns.** Two instances of one library never run Emela at the same time. That is
  fine for one controller. Parallel work needs a second runtime, which today means a copy of the
  .so under another name: the check "two copies of the library" runs both at once with 0 wrong
  replies.
- **A defect ends the process.** `em_export_leave` calls `exit()` when the launch ended with a
  defect (a panic, an index out of range). In Nav2 that is the controller_server. A `fails` of the
  handler is caught by the adapter and becomes an `'e'` reply, which `EmelaController` throws as
  `std::runtime_error`. Turning defects into a return value needs an Emela change.

What `check` verifies, through `pluginlib::ClassLoader`:

```text
ok   a straight plan: forward, no turn (v 0.500000, w 0.000000)
ok   a plan to the left: forward, turning left (v 0.500000, w 1.000000)
ok   the same command from another thread
ok   two threads, two instances of one library (calls take turns), 2000 calls each: 0 wrong
ok   two copies of the library (two runtimes, in parallel), 2000 calls each: 0 wrong
ok   after every instance is gone, a new one computes the same command
ok   a missing library is an exception, not a crash
all checks passed
```

## 3. The cost of one call

`emela_plugin_host <lib> bench`, release build (`-O2` from emela, `Release` for the package).
"export" calls `rclemel_compute` directly on the calling thread, on a copy of the .so so that its
runtime is not the one the plugin's thread owns. "plugin" is `computeVelocityCommands` through
pluginlib: two `rclcpp` serializations, the hand-off to the library's thread, the export, and the
Twist deserialization.

Five runs in one exclusive slot of the machine (load average 1.7 to 2.1 on 20 cores). Each cell
is the median of the five p50 values, with their range:

| Path poses | export p50 | plugin p50 | plugin p99, worst run | plugin max, worst run |
|---:|---:|---:|---:|---:|
| 0 (type query) | 0.2 µs (0.2 to 0.2) | | | |
| 10 | 19.1 µs (18.8 to 19.2) | 51.3 µs (51.0 to 51.6) | 140 µs | 515 µs |
| 100 | 154 µs (153 to 154) | 192 µs (192 to 196) | 416 µs | 1.7 ms |
| 1000 | 1.54 ms (1.53 to 1.56) | 1.70 ms (1.66 to 1.71) | 2.38 ms | 3.7 ms |

2000 calls per cell (300 for 1000 poses). Every run also checks its replies: 100000 calls with a
10-pose path gave 0 wrong replies.

What limits it:

- **The launch is not the cost.** A call with two empty inputs (launch, the adapter, a short
  reply) takes 0.2 µs. Starting the runtime on the first call takes 18 to 24 µs, once.
- **Decoding is.** The time grows linearly with the path, about 1.5 µs per PoseStamped (seven
  float64, two int32 and a string). `Rcl.Cdr` reads each field through `Bytes.slice`,
  `Bytes.to_list` and a fold, and float64 through a host call. The follower itself only scans the
  list. This is inferred from the linear growth and the empty-call floor, not from a profile.
- **The plugin adds about 30 to 160 µs**: the thread hand-off (about 30 µs, the gap at 10 poses)
  and the rclcpp serialization of the plan, which grows with it.
- **Deep plans.** `Path.decode` recurses once per pose. 1000 poses run without trouble. Longer
  plans were not tried; a stack overflow there would end the host process like any defect.
- **No leak per launch.** 100000 calls with a 10-pose path: RSS the same before and after in all
  five runs (20740 to 21012 kB).

Against a 20 to 100 Hz control period (50 to 10 ms), a controller that reads a few hundred poses
spends well under 1 ms per cycle. A path of 1000 poses costs 1.7 ms at p50, 3.7 ms at the
maximum seen. Nav2 passes the plan already pruned to the local costmap, which is usually far
shorter. A faster CDR reader would help every mode and belongs to the codec, not to this page.

## Toward a Nav2 plugin

Nav2 is not installed on this machine, and this work did not install it. `plugin_host` defines its
own base class with the data of Nav2's call instead. On the Nav2 main branch
(ros-navigation/navigation2, `nav2_core/include/nav2_core/controller.hpp`, read on 2026-12-20, not
built here) the call is:

```cpp
virtual geometry_msgs::msg::TwistStamped computeVelocityCommands(
  const geometry_msgs::msg::PoseStamped & pose,
  const geometry_msgs::msg::Twist & velocity,
  nav2_core::GoalChecker * goal_checker,
  const nav_msgs::msg::Path & transformed_global_plan,
  const geometry_msgs::msg::PoseStamped & global_goal) = 0;
```

The plan arrives with every call, so the plugin keeps no state between cycles. That fits "one
launch per call". A real `nav2_core::Controller` keeps the body of `EmelaController`, takes the
library path from a parameter in `configure`, implements `cleanup`, `activate`, `deactivate`,
`newPathReceived` and `setSpeedLimit` as no-ops or as fields it passes along, and throws
`nav2_core::ControllerException` on an `'e'` reply.

Next steps, as the issue lists them:

- One generic bridge or a generated one. The adapter is generic over the three message types, so
  one C++ class per Nav2 plugin interface is enough. Only the type names in `configure` change.
- More inputs (velocity, goal) need an adapter with more parameters, or one message that bundles
  them. Both are a few lines in `Rcl.Plugin`.
- Run the follower in Nav2 with a simulator once Nav2 is installed.
- A library may hold only one `@entry(Plugin.compute)` (E5103), so a controller and a planner in
  Emela are two libraries, which also gives them two runtimes.
