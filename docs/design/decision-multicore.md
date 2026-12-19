# Decision: using more than one core (#43)

## 要約（日本語）

- **推奨は「プロセスを分ける」を基本にし、重い計算だけを C のスレッドに出す（#31）。1 つのプロセスで複数の Emela runtime を動かす道は 0.29 では無い。**
- Emela 0.29 の runtime は、プロセスに 1 つの static 変数の集まりで、`em_runtime_thread` も 1 つしか持たない（`emela_runtime.c` で確認）。export を別スレッドから呼ぶのは仕様で未定義（16.7.6）。並列は仕様の範囲外（11.7）で、将来「別ヒープの worker」を検討するとだけ書かれている。
- プロセスを分けると、#16（同じプロセス内の受け渡し）はプロセスの中だけで効く。プロセスの間は Fast DDS の共有メモリを通る。ros2_devkit も 3 プロセスに分けていた。
- #32 の YAML に `group:`（どのプロセスで動かすか。#32 の `process:` は処理の名前なので別の名前にする）を 1 項目足せば、配線は同じまま分け方だけを替えられる。起動前の検査はプロセスをまたいで 1 回で行える。実行中の書き換えは、プロセスごとに行う形になる。
- C に出す形は今の仕組みで書ける：`@external suspend fn` で C の worker スレッドに渡し、終わったら `em_complete_bytes` で返す（どのスレッドからでも呼べる）。#16 も効いたまま。失うのは `TestRos` と js での試験（C の部分は別に試験する）。
- **ユーザーに決めてほしいこと**：(1) 500 Hz の制御と重い処理を同じプロセスに置く必要があるか（遅延の目標はいくつか）。(2) emela 本体に「worker」（別ヒープの並列）を提案するか。(3) C に出してよい処理はどれか（点群・画像など）。

## Evidence labels

- **[measured]**: observed by running something.
- **[read]**: read in a source file, spec or doc. The source is named.
- **[guess]**: an inference or an estimate. Nobody has checked it.

## The question

Emela runs on one thread. Issue #43 cites ros2_devkit, which runs 500 Hz control, 30 Hz point-cloud processing, and perception and planning as three processes. rclemel needs a way to keep several cores busy. The issue names three candidates: split processes, run several Emela runtimes in one process, or move hot code to C (#31). It also asks how each one affects #16 (intra-process delivery) and how much of the split the YAML wiring of #32 can hide.

## What Emela 0.29 gives

- Tasks run on fibers that switch on one thread. "Fibers are not parallel" [read: emela spec v0.29.2, `language/11-concurrency.md` 11.1].
- "Parallel execution on multiple threads is outside the scope of the first version. In the future, parallel primitives limited to pure functions, and messaging between workers with separate heaps, will be considered. Threads and locks will not be exposed in the language" [read: 11.7]. Open question 13 tracks it [read: `spec/open-questions.md`].
- The runtime keeps its state in file-scope statics: the current fiber (`em_cur`), the timers and fds (`em_timers`, `em_fds`), the allocator bins (`em_bins`, no lock), the inbox, and one `em_runtime_thread`, set once by `em_loop_init` [read: `crates/emela-codegen-c/src/emela_runtime.c` at tag v0.29.2, lines 135, 2287, 2998-3037, 3139].
- C may call `em_complete_*` from any thread. These include `em_complete_bytes` and `em_complete_handle`. Every other `em_*` call aborts off the runtime thread [read: `language/12-external.md` 12.6, `emela.h` lines 70-87].
- Calling an exported fn from another thread is unspecified [read: `targets/native.md` 16.7.6].

## Option 1: split processes

Each process is one Emela runtime on one core, plus the C threads of rcl and DDS. This works today with no change to rclemel. `Ros.run` and `Rcl(executor:)` already run one context per process [read: `docs/design/rationale.md`, design axis 5].

- **Cost per message.** Messages between processes are encoded to CDR, cross DDS, and are decoded. On one host Fast DDS uses its shared-memory transport [read: `rationale.md`, "Verification", smoke tests with SHM]. How much that costs against an in-process hand-off is what #17 should measure.
- **Effect on #16.** Intra-process delivery works inside each process only. A topic between two processes goes through DDS, as in rclcpp when two nodes live in different processes. #16 already says "when the same topic has a subscriber outside the process, also send it to DDS", so nothing in #16 changes [read: issue #16].
- **Effect on #15.** Zero-copy loans between processes would be the lever if the DDS copy turns out to dominate [guess].
- **Operations.** More processes mean more memory, separate start-up and separate logs. A crash takes down one group, not all of them, which ros2_devkit also gets.

## Option 2: several Emela runtimes in one process

Not possible with emela 0.29.

- The runtime is process-wide state. A second thread that ran Emela code would share `em_cur`, the allocator bins and the event loop with the first [read: `emela_runtime.c`, above].
- `em_require_runtime_thread` aborts when an `em_*` function runs on another thread than the one `em_loop_init` recorded [read: `emela_runtime.c`, lines 3128-3141].
- Exports from another thread are unspecified [read: 16.7.6], so a C thread cannot start a second launch either.

The only workaround I can see is to load two copies of the program into one process with `dlmopen`, each with its own statics. That needs a shared-library build, which 0.29 does not produce (`c-driven.md`, "How C gets `main`"), and the two copies would talk through C, as two processes do through DDS [guess: untried]. It costs the same as option 1 and adds unsupported ground, so it is not worth building.

The future answer is emela's own workers with separate heaps (11.7). They would give a split inside one process with message passing, which is option 1 without the DDS hop. Nothing in the spec promises a version.

## Option 3: move hot code to C (#31)

The C shim already runs C threads beside the runtime: DDS listener threads, the wait thread, the signal relay. They touch only C state and finish a waiting task with `em_complete_*` [read: `src/rcl_shim.h`, "Who runs where"]. A worker pool for computation follows the same pattern.

```emela
## Runs on a C worker thread. The calling task waits, and the others keep running.
@external(c, "./kernels.c", "kernel_voxel_filter")
suspend fn voxel_filter(cloud: Bytes, leaf_mm: Int) -> Bytes
```

The C side copies the input, queues the job, and returns. A worker thread runs the filter and calls `em_complete_bytes(task, out, len)` from its own thread. The call also registers an `em_after` keepalive before handing the task off, as `rcl_shim.c` does, because tasks held by other threads do not keep a launch from stalling [read: `targets/native.md` 16.7.5].

- **What it gives.** Parallel computation inside one process, so #16 keeps working, and the Emela side stays one thread with no locks.
- **What it costs.** Two `Bytes` copies per call (into C and back). The kernel is C, so it loses `TestRos` and js-target tests, and the type guarantees of Emela. A test needs a pure-Emela version of the kernel or a C test of its own. #31 lists these losses as things to record [read: issue #31].
- **When it pays.** When the work per call is large next to the two copies: point clouds, images, planning. It does not help a node whose time goes to many small messages, where CDR and task switches dominate [guess].

## How #32 hides the split

#32 puts the wiring in YAML and the logic in compiled Emela, selected by name. The process split fits as one more key per node. #32 already uses `process` for the compiled logic, so this document calls the new key `group`.

```yaml
nodes:
  controller:
    process: Control.follow   # the compiled logic, as in #32
    group: control            # nodes with the same group share one OS process
    inputs:
      odom: { topic: /localization/odometry, polling: latest }
    outputs:
      cmd: { topic: joint_command }
    rate: 500
  cloud_filter:
    process: Perception.voxel
    group: perception
    inputs:
      cloud: { topic: /points_raw, trigger: on_input }
    outputs:
      filtered: { topic: /points_filtered }
```

- **Start.** One launcher reads the YAML, starts one OS process of the same binary per `group` value (`main run config.yaml --group control`), and each process runs only its nodes [guess: design, nothing built].
- **Wiring.** A topic between two nodes in one process uses #16. A topic between processes uses DDS. The YAML is the same either way. Moving a node to another process is a change to one line.
- **Check before start.** The type and topic checks of #32 step 2 read the whole file, so they run once across all processes.
- **Change while running.** #32 step 3 applies a change to the nodes it touches. With processes, a change inside one group stays in that process. Moving a node between groups means stopping it in one process and starting it in another, so the launcher has to own that step. The resident service of #32 step 4 is the natural owner [guess].
- **Limits.** YAML cannot hide the cost. A topic at 500 Hz that crosses processes pays the DDS round trip, and the YAML says nothing about that. The check before start could warn when a high-rate topic crosses groups [guess].

## Comparison

| | 1 Split processes | 2 Runtimes in one process | 3 Hot code in C |
|---|---|---|---|
| Works with emela 0.29 | yes | no | yes |
| #16 intra-process | inside each process | n/a | yes, unchanged |
| Cost per message | CDR plus DDS SHM between processes | n/a | two `Bytes` copies per call |
| Testable on `TestRos` and js | yes | n/a | the C kernel is not |
| Hidden by #32 YAML | yes, one `group` key | n/a | no: the kernel is code |
| Effort [guess] | launcher and `--group`: 1 to 2 weeks after #32 | blocked on emela | 1 to 2 days per kernel, after #31 measures |

## Recommendation

1. **Split processes first.** It works now, it is how ros2_devkit and most ROS systems already scale, and with a `group` key in #32 it costs a user one line per node.
2. **Move a kernel to C only when #31 shows it.** Use the `@external suspend fn` worker pattern, which needs no new mechanism and keeps #16.
3. **Do not build on several runtimes per process.** It is not possible in 0.29. If you want it, raise it upstream as a use case for 11.7 workers.

What #17 should measure for this decision: latency p50, p99 and maximum of one topic in three placements (same task group with #16, two processes over Fast DDS SHM, two processes over UDP), at 100 B, 10 kB and 1 MB, with each process pinned to a core. Also measure CPU per message on each side. These numbers say how far apart the 500 Hz loop and the heavy nodes have to be.

## Questions only you can answer

1. Must the 500 Hz control loop share a process with heavier nodes? What latency budget does it have between input and output?
2. Should we propose workers with separate heaps (spec 11.7) to emela, with rclemel as the use case?
3. Which processing may become C (point clouds, images, planning), given that it then loses `TestRos` and js tests?

## Not verified

- Nothing here was compiled or run. The YAML shape, the launcher and the worker pattern are designs.
- The `dlmopen` workaround is untried.
