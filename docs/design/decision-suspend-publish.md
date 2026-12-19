# Decision: should `publish` be a `suspend fn`? (#48)

## 要約（日本語）

- **ユーザーの決定（2026-12-20）**：(a) rclcpp の実装で送る側の待ちが要るなら rclemel でも要るようにする。REP も確かめる。(b) 遅延の層でメッセージの順番を入れ替えない。(c) `suspend fn` にするかは #17 で測ってから決める。
- **rclcpp の `publish` に、送る側で待つ仕組みは無い**（ソースで確認）。`rcl_publish` を呼んだスレッドで 1 回だけ同期で呼び、失敗なら例外。列も再送も待ち直しも無い。Lyrical の rmw_fastrtps の既定（SYNCHRONOUS、資源の上限なし）では、RELIABLE＋KEEP_LAST は満杯なら ACK 前の最古を捨て、RELIABLE＋KEEP_ALL も満杯にならずメモリが増えるだけで、ACK 待ちでは止まらない。止まるのは XML で `max_samples` を設定したときだけで、最大 `max_blocking_time`（既定 100 ms）待って TIMEOUT、rclcpp では例外になる。
- **rclcpp が持つ明示的な待ちは `wait_for_all_acked(timeout)` だけ**（publish とは別の呼び出し）。rclemel にはまだ無い。決定 (a) に従うと、足すべきなのはこれで、`publish` を `suspend fn` にする理由は rclcpp からは出てこない。
- **REP は publish の止まり方も順番も決めていない**（マージ済みの REP を検索）。rcl は「reliable なら止まりうるが、まだ議論中」とし ros2/ros2#255（2016 年から OPEN）を指す。rmw は実装に任せている。順番の要求は design.ros2.org の qos.md（同じ publisher 内で逆にしない）と OMG DDS 1.4（1 つの writer の sample は書いた順）にある。決定 (b) はこれと同じ性質を rclemel の層でも守ること。
- **順番を保つ案は 3 つ**：D1 は今の同期の `fn publish` のまま `wait_for_all_acked` を別の待てる操作として足す（rclcpp と同じ形、最小）。D2 は publisher ごとの列と C の書き込みスレッド（runtime は止まらないが失敗が同期で返らない）。D3 は D2 の列を使う `suspend fn publish_wait` を別の effect に置く。遅延の層は publisher ごとに転送役の task を 1 つ置き、送る時刻を「前の送る時刻」と「今＋遅延」の大きい方にする。
- **#17 で測ること**：既定 QoS での `rcl_publish_serialized_message` 1 回の時間の分布（SHM と UDP）、XML で上限を付けた KEEP_ALL で受け付けられない相手に送ったときの止まる時間と TIMEOUT、V0 と V1 の差、本物の runtime の timer が同じ時刻を FIFO で起こすか。
- 根拠は下の「rclcpp, REPs and DDS on sender-side waiting」節。以前の要約の「推奨は `fn publish` のまま」は、(c) により #17 の結果待ちになった。

## Evidence labels

- **[measured]**: observed by running something.
- **[read]**: read in a source file, spec or doc. The source is named.
- **[guess]**: an inference or an estimate. Nobody has checked it.

In the section on rclcpp, REPs and DDS, **[read-src]** means read in source code and **[read-doc]** means read in documentation, a header comment or a spec. Both are kinds of [read].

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

> Status (2026-12-20): under decision (c) this recommendation waits for #17. Under decision (a), adding `wait_for_all_acked` is recommended regardless; see the section on rclcpp, REPs and DDS. Under decision (b), the per-message Spawn layer in step 1 is replaced by one forwarder task per publisher.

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

Answered on 2026-12-20 (issue #48):

1. **(a)** If rclcpp's implementation needs sender-side waiting, rclemel must support it too. Check the REPs. See the next section.
2. **(b)** A delay layer must never reorder messages: reordering changes the meaning.
3. **(c)** Decide on `suspend fn` after measuring in #17.

## rclcpp, REPs and DDS on sender-side waiting

Decision (a) asks whether rclcpp's implementation needs sender-side waiting. This section answers from the sources Lyrical actually builds. Nothing here was run; every claim is from reading, except where marked [guess].

### Versions read

- Lyrical's `ros2.repos` pins `ros2/rclcpp`, `rcl`, `rmw`, `rmw_fastrtps` and `rclpy` to branch `lyrical`, and `eProsima/Fast-DDS` to `3.6.x` [read-src: https://raw.githubusercontent.com/ros2/ros2/lyrical/ros2.repos].
- Commits read (branch heads on 2026-12-20, not release tags): rclcpp `f42dacf3`, rcl `3266126f`, rmw `a63c7276`, rmw_fastrtps `a03bd2c5`, Fast-DDS `ceccd915`, rclpy `82d72552`, ros2/design `93a415bf`, ros-infrastructure/rep `11ca24a4`.
- Below, `rclcpp:`, `rcl:`, `rmw:`, `rmw_fastrtps:` and `Fast-DDS:` mean `https://github.com/<org>/<repo>/blob/<that commit>/`.

### Does rclcpp's implementation need sender-side waiting?

**No wait inside `publish`, beyond an implicit, bounded one. One explicit wait, as a separate call.**

1. `Publisher::publish` calls `rcl_publish` once on the calling thread (the serialized path calls `rcl_publish_serialized_message`). Any status other than OK is thrown. There is no queue, retry or wait loop [read-src: rclcpp: `rclcpp/include/rclcpp/publisher.hpp` L430-462]. The serialized path, the one that matches rclemel, throws on every non-OK status. Only the inter-process path returns silently on `PUBLISHER_INVALID` after shutdown.
2. Errors flatten on the way up. rmw_fastrtps turns any non-OK `write_w_timestamp`, `RETCODE_TIMEOUT` included, into `RMW_RET_ERROR` "cannot publish data" [read-src: rmw_fastrtps: `rmw_fastrtps_shared_cpp/src/rmw_publish.cpp` L65-70, L117-122, L153-158]. rcl turns that into `RCL_RET_ERROR` [read-src: rcl: `rcl/src/rcl/publisher.c` L284-310], and rclcpp throws the generic `RCLError` [read-src: rclcpp: `rclcpp/src/rclcpp/exceptions/exceptions.cpp` L66-76]. A timed-out publish is just an error, and the message is dropped. rclemel's `RclError` already matches this.
3. rmw_fastrtps forces `SYNCHRONOUS_PUBLISH_MODE` unless `RMW_FASTRTPS_PUBLICATION_MODE` or `RMW_FASTRTPS_USE_QOS_FROM_XML` says otherwise. It never sets `max_blocking_time` or resource limits; for keyed types it sets them to 0, meaning unlimited [read-src: rmw_fastrtps: `rmw_fastrtps_shared_cpp/src/participant.cpp` L299-327, `rmw_fastrtps_cpp/src/publisher.cpp` L236-306, `rmw_fastrtps_shared_cpp/src/utils.cpp` L185-196]. In SYNCHRONOUS mode the data is sent on the user's thread [read-doc: rmw_fastrtps: `README.md` L34-64].
4. Fast DDS 3.6.x defaults: `max_blocking_time` 100 ms; `max_samples`, `max_instances` and `max_samples_per_instance` unlimited [read-src: Fast-DDS: `include/fastdds/dds/core/policy/QosPolicies.hpp` L576-582, L1764-1774].
5. **KEEP_LAST** (rclemel's default, with RELIABLE [read-src: `src/rcl_shim.c` L725-735]): a full history removes the oldest change even if it is unacknowledged. It does not wait for acks [read-src: Fast-DDS: `src/cpp/fastdds/publisher/DataWriterHistory.cpp` L174-183].
6. **KEEP_ALL** with the defaults: the history limit is `max_samples`, which is unlimited, so the history is never full. Write does not wait for a slow reader; memory grows instead [read-src: Fast-DDS: `DataWriterHistory.cpp` L46-68, `src/cpp/rtps/history/WriterHistory.cpp` L190-192, `src/cpp/rtps/history/CacheChangePool.cpp` L57-70; "memory grows" is derived from the code, not measured].
7. **KEEP_ALL with `max_samples` set in XML** (the topic-name profile is always loaded): a full history makes write wait up to `max_blocking_time` for an acked change. If none frees, write returns `RETCODE_TIMEOUT`, and rclcpp throws [read-src: Fast-DDS: `DataWriterHistory.cpp` L156-243, `src/cpp/rtps/writer/StatefulWriter.cpp` L1633-1673, `src/cpp/fastdds/publisher/DataWriterImpl.cpp` L1115-1131; rmw_fastrtps: `rmw_fastrtps_cpp/src/publisher.cpp` L241]. ASYNCHRONOUS mode does not remove this wait: the full-history check runs on the caller's thread before the flow controller [read-src: Fast-DDS: `DataWriterHistory.cpp` around L271-287].
8. **Other stops under the defaults.** The writer mutex is taken with no time limit unless Fast DDS is built with `STRICT_REALTIME`, which defaults to OFF [read-src: Fast-DDS: `DataWriterImpl.cpp` L1051-1062, `src/cpp/CMakeLists.txt` L41-46; how the Lyrical binaries are built was not checked]. UDP `non_blocking_send` defaults to false, but the blocking send is capped: on non-Windows Fast DDS sets `SO_SNDTIMEO` to the time left before `max_blocking_time` and drops the packet on timeout [read-src: Fast-DDS: `include/fastdds/rtps/transport/UDPTransportDescriptor.hpp` L67-75, `src/cpp/rtps/transport/UDPTransportInterface.cpp` L540-617]. Edge cases: a deadline already past gives a timeout of 0, which on POSIX means no limit [guess], and on Windows the option is not set. Shared memory drops the buffer when the peer's port is full and does not wait [read-src: Fast-DDS: `src/cpp/rtps/transport/shared_mem/SharedMemTransport.cpp` L600-616].
9. **The explicit wait.** `PublisherBase::wait_for_all_acked(timeout)` is the only sender-side wait in rclcpp: negative waits forever, zero polls, RELIABLE only, false on timeout [read-src: rclcpp: `rclcpp/include/rclcpp/publisher_base.hpp` L238-273; rcl: `rcl/src/rcl/publisher.c` L365-372; rmw_fastrtps: `rmw_fastrtps_shared_cpp/src/rmw_publisher.cpp` L135-140]. rclpy exposes it too and holds the GIL while it or `publish` blocks [read-src: rclpy: `rclpy/src/rclpy/publisher.cpp` L130-190]. rclrs has no wrapper [read-src: ros2_rust `f879c761`: `rclrs/src/publisher.rs` L205-235]. rclemel's shim has none [read-src: `grep -rn all_acked src` finds nothing].
10. rclcpp intra-process requires KEEP_LAST and writes into a ring buffer that overwrites the oldest entry, so it does not block [read-src: rclcpp: `publisher.hpp` L150-163, `rclcpp/include/rclcpp/experimental/buffers/ring_buffer_implementation.hpp` L70-88]. The design doc's intra-process KEEP_ALL FIFO [read-doc: ros2/design: `articles/intraprocess_communication.md` L151-152] is out of date: current rclcpp rejects it.

**Answer to (a).** rclcpp does not wait inside `publish` by design. It can stop briefly inside the middleware: at most about `max_blocking_time` when XML sets resource limits, and for an unbounded time only on a contended mutex. A timeout is an error. The one wait rclcpp gives the caller is `wait_for_all_acked`. Under decision (a), rclemel should add that, as a separate operation [guess: inference from points 1-9]. Today's `fn publish` already behaves like rclcpp's publish called from a single-threaded executor [guess: the executor code was not opened].

### What the REPs and specs say

- **No merged REP specifies publish blocking, backpressure or sender-side waiting** [read-src: grep over `rep-*.rst` at rep `11ca24a4`; a negative result]. The only QoS REP is REP-2003 (Draft), which sets map and sensor QoS defaults [read-doc: rep: `rep-2003.rst` L4, L22-36]. REP-2000 has no Lyrical entry yet.
- rcl: publish is "a potentially blocking call". With reliable it "may block until space in the publish queue is available"; with best effort it should not. The blocking behaviour is "still a point of dispute", see ros2/ros2#255 [read-doc: rcl: `rcl/include/rcl/publisher.h` L278-302]. `rcl_publish_serialized_message` has the same behaviour [read-doc: same file, L346].
- rmw: whether `rmw_publish` is sync or async, blocking or not, is implementation defined [read-doc: rmw: `rmw/include/rmw/rmw.h` L499-520].
- ros2/ros2#255, "add option for controlling the blocking behavior of publish", has been OPEN since 2016-07-06 [read-doc: `gh issue view 255 -R ros2/ros2`].
- `rmw_qos_profile_t` has no field for a sender wait such as `max_blocking_time` [read-src: rmw: `rmw/include/rmw/types.h` L579-623].
- Order: qos.md asks rmw implementations never to let a later message from the same publisher be taken before an earlier one [read-doc: ros2/design: `articles/qos.md` L112-118]. OMG DDS 1.4 §2.2.3.14: samples from one DataWriter enter the reader in write order, under RELIABLE and BEST_EFFORT. §2.2.3.17 DESTINATION_ORDER is about several writers, and Fast DDS 3.6.x does not implement it [read-doc: OMG formal/2015-04-10, read from an unofficial GitHub copy because omg.org returned 403; Fast-DDS-docs 3.6.x `docs/fastdds/dds_layer/core/policy/standardQosPolicies.rst` L80-86].
- OMG DDS 1.4 §2.2.3.18: KEEP_ALL + RELIABLE blocks the DataWriter once RESOURCE_LIMITS are reached, up to `max_blocking_time`, then TIMEOUT [read-doc: same copy]. That is the DDS rule; with rmw_fastrtps defaults the limits are never reached (point 6).

**For (b).** No source requires order across publishers. Per publisher, order is a DDS guarantee and a qos.md requirement. So rclemel's duty is one rule: **for each publisher, call write in the order the user called `publish`.**

### Order-preserving designs for sender-side waiting

Rules every design follows [guess: design reasoning on top of OMG §2.2.3.14]:

- One consumer per publisher. No thread pool.
- No path that bypasses a non-empty queue.
- No retry of a failed message after a later one. A gap is allowed, an overtake is not.

| | D1: sync `fn publish` + `wait_for_all_acked` | D2: per-publisher queue + one C writer thread | D3: `suspend fn publish_wait` in a separate effect |
|---|---|---|---|
| Shape | Today's `fn publish`, unchanged. Add `suspend fn wait_for_all_acked(slot, timeout)` in `Wait` or a new effect, run on a C helper thread that completes the task | `fn publish` copies the bytes into the publisher's FIFO and returns. One C thread per publisher, or one for all with per-publisher FIFOs, calls write | Parks the task and writes through D2's queue and thread; the timeout comes back to the caller |
| Same as rclcpp | yes (publish and the explicit wait) | no: write errors are not returned to the caller | yes for the error, no for the extra effect |
| Runtime thread can stop | yes, as in rclcpp: about 100 ms only with XML limits, unbounded only on a contended mutex | no | no |
| `Port` stays Immediate, `Publish[M]` unchanged | yes | yes | yes. Only callers of `publish_wait` lose atomicity |
| Order | kept: one thread, synchronous | kept: one consumer | kept, if `fn` and `publish_wait` on one publisher share the queue |
| When the queue is full | n/a | `RclError`, or drop the oldest like KEEP_LAST | wait, then `RclError` on timeout |
| Cost | smallest | a C thread, a copy per message, a new failure path | D2 plus a new effect |

[guess: all three are designs, none is built]

**Delay layer (b).** Spawning one task per message keeps order only if the real runtime wakes equal deadlines in FIFO order; that is documented only for TestClock (see "Delay with `Spawn`" above). Instead, use one forwarder task per publisher that takes from a FIFO and sleeps until `send_time = max(previous send_time, now + delay)`. That cannot reorder, even with a random delay [guess: correct by construction, not built]. A delay before rcl does not shorten lifespan, because rmw_fastrtps stamps the message just before write [read-src: rmw_fastrtps: `rmw_fastrtps_shared_cpp/src/rmw_publish.cpp` L62-63, L114-115].

### What #17 must measure to decide (c)

1. **Time per `rcl_publish_serialized_message` at rclemel's default QoS** (KEEP_LAST 10, RELIABLE): median, p99 and maximum, at 100 B and 64 kB. Run it twice: same host (SHM) and with UDP forced. A same-host run normally goes over SHM, which drops instead of blocking [guess: not checked that SHM is selected], so it hides the UDP stop.
2. **The stop that rclcpp has too.** RELIABLE + KEEP_ALL with `max_samples` set by an XML profile, sending to a reader that cannot accept (also KEEP_ALL with finite limits, not taking). Expect stops near 100 ms ending in `RclError`. A reader that merely does not take is not enough: Fast DDS acks when the sample lands in the reader history, on Fast DDS threads, not when the application takes it [read-src: Fast-DDS: `src/cpp/rtps/reader/StatefulReader.cpp` L826, L1237].
3. **V0 against V1** from the benchmark above: the cost of a `suspend fn` operation resumed on the spot.
4. **Order on the real runtime**: whether its timer wakes tasks with the same deadline in FIFO order. This decides whether the per-message Spawn layer is allowed, or only the forwarder.

How to read it [guess]: if (1) and (2) show stops that are rare and bounded near 100 ms, D1 matches rclcpp and is enough. Add `wait_for_all_acked` and keep `fn publish`. If the stops are long or frequent enough to break timers in the same program, add D2, and D3 for callers that want the error. `suspend fn publish` on `Publish[M]` is needed only if V1 costs little and a caller needs a wait inside every publish, which rclcpp does not give.

### Not confirmed in this section

- The OMG DDS spec was read from an unofficial copy, not from omg.org.
- The STRICT_REALTIME setting of the Lyrical binaries, the transport selected on one host, and rclcpp's executor code were not checked.
- Lyrical's `rmw_fastrtps_cpp/src/rmw_publish.cpp` L239-277 has a separate path for buffer-aware publishers that logs write failures and returns OK. rclemel's serialized publish does not use it [read-src: rmw_fastrtps: `rmw_fastrtps_cpp/src/rmw_publish.cpp` L280-287].

## Not verified

- Nothing here was compiled or run. The `DelayPublish` handler and the `Flow` effect are sketches.
- The cost of an on-the-spot `suspend fn` is not known. Whether a write blocks with rclemel's QoS is now known from source (it should not, under rmw_fastrtps defaults), but has not been run.
- Point 2 of "What a `suspend fn publish` would buy" assumed a RELIABLE write blocks at resource limits. Under Lyrical's rmw_fastrtps defaults the limits are unlimited, so that block needs an XML profile (see the section on rclcpp, REPs and DDS).
