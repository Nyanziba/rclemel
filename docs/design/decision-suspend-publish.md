# Decision: should `publish` be a `suspend fn`? (#48)

## 要約（日本語）

- **推奨は `fn publish` のまま。** 送る側の遅延は `Spawn`（`start` は待たない `fn`）で後から送る層で書き、受け取る側の遅延は #22 で通った形を使う。背圧が本当に要る通信層（#18 の Zenoh など）が出てきたら、`Port` とは別の effect に待つ操作を 1 つ足す（`Wait` を `Port` から分けたときと同じ形）。
- `suspend fn` にすると `Port` が Immediate でなくなる。`Ros` の登録表は「`Port` だけを使う関数は途中で task が切り替わらない」ことを前提にしている（ros-api.md）。また `publish` を呼ぶたびに task が切り替わりうるので、利用者のコードの `x = st.get(); pub.publish(m); st.set(x + 1)` が原子的でなくなる。handler の `fn` 操作や Immediate が要る場所からは `publish` を呼べなくなる（E4303）。
- 利点もある。Fast DDS の RELIABLE の write は資源の上限で止まることがあり、今はそのとき runtime のスレッドごと止まる。`suspend fn` なら C の別スレッドに渡して待てる。ファイルへの記録（Std.FileSystem はすべて `suspend fn`）も送る側で書ける。
- 速さの差は測っていない。#17 で測る試験を下に書いた。差が小さくても、上の型の理由で推奨は変わらない。
- **ユーザーに決めてほしいこと**：(1) 送る側でしか表せない意味（送った順のままファイルに記録する、KEEP_ALL で相手を待つ）が要るか。(2) 遅延の層で、遅らせた結果メッセージの順番が入れ替わってよいか。(3) 測る前に方針を決めてよいか、測ってから決めるか。

## Evidence labels

- **[measured]**: observed by running something.
- **[read]**: read in a source file, spec or doc. The source is named.
- **[guess]**: an inference or an estimate. Nobody has checked it.

## The question

The prototype of #22 found that a layer cannot wait inside `publish`. A `FaultInjector` whose `publish` called `clock.sleep(...)` failed with E4303, "operation publish is not a suspend fn" [read: issue #22, prototype comment]. So a fault layer cannot delay on the sending side, and `publish` cannot express backpressure (wait while the peer is full). Issue #48 asks whether `publish` should become a `suspend fn`.

## How `publish` works today

- The user effect is `effect Publish[M] { fn publish(message: M) -> () fails Shutdown | RclError }` [read: `src/rcl.emel`, line 85].
- `Publisher[M].publish` encodes and calls `port.publish(slot, cdr)` [read: `src/rcl.emel`, lines 211-228].
- `Port.publish` is a `fn`, and no operation of `Port` suspends. The only suspending operations live in a separate effect, `Wait` [read: `src/rcl.emel`, lines 152-190].
- Under `Rcl`, `port.publish` is one call of `rcl_publish_serialized_message` on the runtime thread [read: `src/rcl_shim.h`, "Who runs where"].

The split between `Port` and `Wait` was deliberate. A function whose effects are all Immediate runs with no task switch, and `Ros` relies on it: "the functions that read and write the registry use only Immediate effects (`Port`, `NodeScope`, `State`), so each runs as one step. Two tasks that use a topic for the first time at once still open one entity" [read: `docs/design/ros-api.md`, "Who owns the entities"]. The spec states the rule: "a switch to another task can happen at any call that can suspend. A stretch with no call that can suspend runs atomically" [read: emela spec v0.29.2, `language/11-concurrency.md` 11.1].

## What a `suspend fn publish` would change

These follow from the spec, not from a build.

1. **`Port` stops being Immediate.** Whether an effect is Immediate depends on its declaration, not on the handler [read: `language/08-effects.md` 8.1]. A handler that resumes on the spot avoids Async (8.7) but does not make the effect Immediate. Every helper in `Ros` that touches `Port` then becomes a possible task switch. That is the bug `ros-api.md` describes from the time `wait` was inside `Port`: a stale `State[Graph]` written back, an entity lost, or a closed slot reused. The fix would be to move `publish` out of `Port` into its own effect, so this cost is avoidable but real.
2. **`Publish[M].publish` must become a `suspend fn` too.** A `fn` operation whose body may suspend is E4303 [read: 8.1]. The change reaches the public API.
3. **Every `publish` becomes a point where other tasks run.** In user code, `x = st.get(); pub.publish(m); st.set(x + 1)` is atomic today and would not be [read: 11.1]. Nothing in the type of the user's function shows it, so this breaks silently.
4. **Some places can no longer publish.** The body of a `fn` operation of any handler, a function that must be Immediate, and code inside the callback of an external function cannot call a `suspend fn` [read: 8.1, E4303, and `library/api.md`: "Tcp is not Immediate, so it cannot be used inside the callback of an external function"].
5. **The cost of each call may grow.** I do not know what an on-the-spot `suspend fn` operation costs on native next to a `fn` operation [guess: probably small, possibly a continuation allocation]. The benchmark below measures it.

## What a `suspend fn publish` would buy

1. **A sender-side delay layer.** The layer that #22 could not write.
2. **Backpressure that does not freeze the runtime.** With RELIABLE, a Fast DDS `write` "may block the write operation if certain scenarios are met (resource limits reached for instance)" [read: Fast DDS `examples/cpp/benchmark/README.md`, via Context7]. Today that block happens inside `port.publish` on the runtime thread, so every Emela task stops until it returns [guess: follows from the call being synchronous on that thread; not observed]. A `suspend fn` could hand the write to a C thread and park the task. Without one, the shim can only refuse or drop.
3. **Sender-side recording to a file.** Every operation of `Std.FileSystem` is a `suspend fn` [read: `library/api.md`, `[api.std.file-system]`]. A recorder layer inside a `fn publish` must buffer in memory and flush somewhere else.
4. **Transports whose writes wait.** A pure-Emela Zenoh handler (#18, option B2) writes with `Tcp.write`, which is a `suspend fn` [read: `[api.std.tcp]`].

## Alternatives that keep `fn publish`

### Delay with `Spawn`

`Spawn.start` is a `fn` and "is not a suspension point" [read: 11.3]. A layer's `fn publish` can therefore start a background task that sleeps and then forwards.

```emela
handler DelayPublish(delay_ms: Int): Port {
  fn publish(slot, cdr) {
    outer <- Port
    clock <- Clock
    bg <- Spawn
    bg.start(|| {
      clock.sleep(self.delay_ms)
      outer.publish(slot, cdr)
    })
  }
  # every other operation forwards to `outer`
}
```

This type-checks on paper: the body calls only `start`, and the closure that sleeps is not called in the body [guess: not compiled; #22 proposed it and did not build it]. Two properties need care.

- **Order.** With a fixed delay, the sends wake in the order they slept, so order is kept. TestClock wakes fibers with the same time in the order they called `sleep` [read: 8.8 `[effect.state]`, TestClock]. With a random delay, messages can overtake each other. That models a lossy UDP path. It does not model a RELIABLE DDS writer, which delivers in order [guess].
- **Errors.** A failed forward (for example `Shutdown`) ends in `Task.Background`'s `on_failure`, not at the caller of `publish` [read: 11.3]. A fault layer can accept that.

### Delay on the receiving side only

#22 built this. `take` is a `suspend fn`, and a layer called `Clock.sleep` there [read: issue #22]. Delaying every message a subscriber sees covers most tests of a node's timing. It cannot give two publishers of one topic different delays for the same subscriber.

### A separate effect for waiting senders

When a transport or a user really needs backpressure, add one suspending operation in its own effect, as `Wait` was split from `Port`. For example, `suspend fn writable(slot: Slot) -> ()` in a `Flow` effect: a sender that wants to wait calls it before `publish`. `Port` stays Immediate, `Publish[M].publish` stays a `fn`, and only code that asks for waiting pays for it [guess: design, not built]. A transport whose writes wait (Zenoh over `Std.Tcp`) can keep `fn publish` by `try_offer` into a `Queue`, which is not a suspension point and drops on full like KEEP_LAST, with a writer task that drains it [read: 11.10].

## Comparison

| | `suspend fn publish` | `fn publish` + Spawn delay | `fn publish` + receive-side delay | `fn publish` + separate `Flow` effect |
|---|---|---|---|---|
| Sender-side delay | yes | yes, order kept for fixed delay | no | no |
| Backpressure | yes | no | no | yes, opt-in |
| `Port` stays Immediate | no (unless `publish` moves out) | yes | yes | yes |
| User code atomicity around `publish` | lost | kept | kept | kept unless `writable` is called |
| Publish from a `fn` operation | no | yes | yes | yes |
| Built so far | no | no | yes (#22) | no |
| Change to public API | `Publish[M]` | none | none | one new effect |

## Recommendation

**Keep `fn publish`.** The costs of a `suspend fn` fall on every user of `Publish[M]` and on the `Ros` registry. Most of its benefits fall on fault layers, which `Spawn` and receive-side delays already cover.

1. Write the sender-side delay layer with `Spawn`, and check it with `emela check` and one `TestRos` test of ordering (about one day).
2. If a transport needs waiting writes, use `try_offer` and a writer task inside the handler.
3. If a user needs backpressure, add a separate suspending effect. Do not change `Publish[M]`.
4. Fix the frozen-runtime case separately. A RELIABLE write that blocks inside `rcl_publish_serialized_message` stops every task. Measure whether it happens with the QoS rclemel uses, before designing around it.

## The benchmark that would settle the cost (#17)

The cost question is the one fact a run can answer, so measure it before anyone argues from speed. Use the native target, a release build, the process pinned to one core, five runs per case, and report the median of the runs.

**Micro: the cost of the effect call.** One task publishes 1,000,000 messages of 16 B through a null port handler that drops the bytes, so neither DDS nor CDR is in the number. Time batches of 10,000 with `Instant` and report ns per publish (median and p99 of the batches) and live objects before and after.

| Case | What it isolates |
|---|---|
| V0 | today: `fn` all the way down |
| V1 | `Publish[M].publish` and the port's `publish` as `suspend fn`, resumed on the spot |
| V2 | V0 with one pass-through layer on `Port` |
| V3 | V0 with the Spawn delay layer at `delay_ms: 0` (one task per message) |

**End to end: the cost inside a real publish.** A talker and a listener over Fast DDS on the `Events` executor, payloads of 100 B and 64 kB, at 1 kHz and flat out. Report latency p50, p99 and maximum, and CPU of the publishing process, for V0 and V1.

**How to read it.**

- If V1 costs less than 5 % more than V0 end to end at 100 B, speed is not an argument either way. The decision rests on the type costs above, and the recommendation stands.
- If V1 allocates per publish or costs more than 20 % more in the micro case, that is a second reason against it.
- V3 prices the Spawn layer. It runs only in tests and fault runs, so even a large number is acceptable if the layer stays out of production.

Check each number with **benchmark-checklist** before acting on it: for example, a null handler that the compiler inlines away measures nothing.

## Questions only you can answer

1. Do you need sender-side meaning that `Spawn` cannot give: a recording in exact send order written to a file inside `publish`, or a KEEP_ALL sender that waits for a slow peer?
2. May a delay layer reorder messages (random delay), or must it keep order (fixed delay only)?
3. Is the recommendation enough to proceed, or do you want the benchmark first?

## Not verified

- Nothing here was compiled or run. The `DelayPublish` handler and the `Flow` effect are sketches.
- The cost of an on-the-spot `suspend fn`, and whether a blocking RELIABLE write occurs with rclemel's QoS, are not known.
