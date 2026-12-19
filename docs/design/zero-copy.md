# Zero-copy and loaned messages (#15)

Research for issue #15: where rclemel copies message bytes today, what Emela 0.29.1 allows at the
C boundary, whether loaned messages work on Lyrical with Fast DDS, and how an Emela value could
relate to a loaned buffer. No code path in `src/` changes with this document. The probes are
throwaway and live under `bench/zero-copy/` so the numbers can be rerun.

## 要約（日本語）

- **前提の訂正。** publish の境目（Emela → C）ではコピーは起きていない。`Bytes` 引数はランタイムの
  バッファをそのまま `const uint8_t *` で渡しており、シムも `msg.buffer = data` で rmw に渡す。
  コピーは Emela 側の `Bytes.concat`（2 回）、rmw/Fast DDS の中（2 回）、受信側の
  `em_from_host_bytes`（1 回）と `Cdr.reader` の `Bytes.slice`（2 回）で起きている。
- **loaned message は Lyrical + rmw_fastrtps_cpp 9.4.11 で動く。** 固定長の型
  （`geometry_msgs/msg/Accel`、`uint8[N]` の自作型）で `can_loan` が真になり、borrow → publish →
  take_loaned → return が通り、中身も一致した。ただし購読側は `disable_loaned_message = false`
  を明示する必要がある（rcl の既定は真）。
- **ただし既定では data sharing が切られており、loan してもコピーは消えない。**
  rmw_fastrtps_cpp は `RMW_FASTRTPS_USE_QOS_FROM_XML=1` でない限り
  `data_sharing().off()` を設定する。この場合 loan は rmw のシリアライズを省くだけで、
  共有メモリ transport が送受信で 1 回ずつコピーする。
- **data sharing を有効にすると本当にゼロコピーになる。** `RMW_FASTRTPS_USE_QOS_FROM_XML=1` の下で、
  loan 経路の publish は「Emela の `Bytes` → loan」の 1 回だけ、購読側は loan を直接読めば 0 回。
  1 MiB の遅延の中央値は既定の約 11〜13 ms から、今の経路のままで 1.0〜1.9 ms、loan で
  0.4〜0.9 ms、loan を直接読むと 0.3〜0.6 ms に落ちた（騒がしい共有機での参考値）。
  `RMW_FASTRTPS_USE_QOS_FROM_XML=1` の下でも `verify.sh` は全部通った。
- **Emela 側の符号化が支配的になりうる。** `uint8` を 1 要素ずつ `Cdr` で書くと 64 KiB で 2〜4 ms
  （1 MiB あたり 50〜60 ms）かかり、transport の全コピーより桁違いに大きい。バイト列のフィールドは `Bytes` のまま 1 回で
  書く・読む API（`write_bytes`/`read_bytes`）が先に要る。
- **Emela 0.29.1 のままでできる最小の経路：** loan を slot 表のハンドルにし、`Port` の同期操作の中で
  borrow → `Bytes` を書き込む → publish、take_loaned → 必要な範囲だけ `Bytes` にコピー → return を
  終える。待ち（suspend）を挟まないので寿命の問題は生じない。コピーは publish 1 回、受信 2 回
  （C の malloc とランタイムの取り込み）。
- **本当のゼロコピーには Emela 本体の拡張が要る。** (1) ホストが書き込める `Bytes` を確保する
  API（受信のコピー 1 回減）、(2) `Bytes.concat` を 1 回のコピーにする、(3) 外部メモリを
  `with` の範囲だけ読み書きできる「借用ビュー」型。提案は末尾。
- **結論：** 今回は調査と計測のみで、`src/` への実装は入れない（マージしない）。次の一手の候補と
  決めてほしい点は「Decisions for the user」に書いた。

## Where the copies are today

The path for one message of N payload bytes, with a codec that keeps a byte array as one `Bytes`
field. Counts are payload-sized copies, measured with an `LD_PRELOAD` interposer on `memcpy`,
`memmove` and their `_chk` variants (`bench/zero-copy/memcount.c`), not read from code.

Publish (`Publisher.publish` -> `Rcl.publish` -> `rclem_slot_publish`):

| Step | Where | Copies |
| --- | --- | --- |
| Encode | `Cdr.finish` calls `Bytes.concat` (`src/rcl/cdr.emel:25`); the runtime's `em_bytes_concat` grows an `em_buf` and then copies it into the result | 2 |
| Boundary | `rclem_slot_publish(v0, em_bytes_data(v1), em_bytes_len(v1))` in the generated `main.c`; a `Bytes` parameter is borrowed (`emela.h`), and the shim sets `msg.buffer = data` (`src/rcl_shim.c:955`) | 0 |
| rmw + Fast DDS | `rcl_publish_serialized_message`: copy into the writer's payload, then `SharedMemTransport::send` copies into the segment (backtrace in the probe) | 2 (1 with data sharing) |

Take (`rclem_slot_take` -> `Rcl.take` -> `Message.decode`):

| Step | Where | Copies |
| --- | --- | --- |
| rmw + Fast DDS | transport -> reader history -> `rcl_take_serialized_message` buffer | 3 (2 with data sharing) |
| Boundary | `em_from_host_bytes` does `em_str_from(data, len)` and `free(data)` (runtime, `emela.h`: "The runtime copies a returned one") | 1 |
| Decode | `Cdr.reader` slices the body (`src/rcl/cdr.emel:65`), and each field read slices again (`take`, `cdr.emel:139`) | 2 |

So a 1 MiB message is copied about 10 times end to end today (8 with data sharing), and the C
boundary accounts for one of them, on the take side only.

A codec that writes a `uint8[]` element by element (`write_u8` per byte, the only primitive `Cdr`
has today) is far worse than all of the above: it allocates one `Bytes` and one list cell per byte.

## What Emela 0.29.1 allows at the boundary

- Boundary types are `Int`, `Int64`, `Float`, `Bool`, `String`, `Bytes` and `@external type`
  handles. `Array` exists in the standard library but cannot cross (E5204). There are no
  pointers and no way for Emela code to read or write foreign memory.
- A `Bytes` argument is borrowed: the host sees the runtime's own bytes, valid until the call
  returns (or until the task completes for a `suspend fn`). Publishing from a `Bytes` therefore
  costs no boundary copy.
- A returned `em_bytes` (and `em_complete_bytes`) is always copied into a new runtime object and
  the host buffer freed. There is no API for the host to allocate a runtime `Bytes` and fill it.
- A `Bytes` is an immutable runtime string object. Emela cannot hand C a writable region, and
  C cannot lend Emela a view of its memory.

So within 0.29.1 a loaned buffer can only be reached by C code that Emela drives through
externals: Emela can push bytes into it (one copy each) and pull bytes out of it (two copies:
C's `malloc` plus the runtime's import), never look at it in place.

## Do loaned messages work on Lyrical?

Probe: `bench/zero-copy/probe.c`, one process, `rosidl_typesupport_c` handles found by `dlopen`
as the shim does, `FASTDDS_BUILTIN_TRANSPORTS=SHM`, `ROS_DOMAIN_ID=72`.

| Type | `sizeof` | CDR body == C struct | can_loan pub / sub | borrow, publish, take_loaned | content |
| --- | --- | --- | --- | --- | --- |
| `geometry_msgs/msg/Accel` | 48 | yes | 1 / 1 | ok | equal |
| `geometry_msgs/msg/PoseWithCovariance` | 344 | yes | 1 / 1 | ok | equal |
| `zc15_msgs/msg/Blob64K` (`int64 stamp`, `uint8[65536] data`) | 65544 | yes | 1 / 1 | ok | equal |

Findings:

- `rcl_publisher_can_loan_messages` is true for plain (fixed-size, no strings or sequences)
  types: rmw_fastrtps_cpp sets it from `type_support->is_plain()` (`publisher.cpp:349` at tag
  9.4.11).
- Subscriptions default to `disable_loaned_message = true` in rcl
  (`rcl/subscription.h:212`: false only if `ROS_DISABLE_LOANED_MESSAGES=0`). The subscription
  must set the option to false to take loans; publishers default to false.
- For these types the CDR body (after the 4-byte encapsulation header) is byte-identical to the
  C struct. A shim can memcpy an Emela CDR body into a loan without introspection, and back.
- **Data sharing is off by default.** rmw_fastrtps_cpp 9.4.11 calls `data_sharing().off()` on
  every DataWriter and DataReader unless `RMW_FASTRTPS_USE_QOS_FROM_XML=1`
  (`publisher.cpp:244-256`, `subscription.cpp:412-417`). Without data sharing a loan saves the
  rmw serialization step only; the shared-memory transport still copies on both sides. With the
  variable set, Fast DDS' default (data sharing AUTO) applies and the loan is real zero-copy.
  The ROS QoS (history, depth, reliability, durability) is still applied on top of the XML
  defaults.
- Only rmw_fastrtps_cpp is installed on this machine; iceoryx and Zenoh rmws were not tested.

## Measurements

Rerun with `bench/zero-copy/run.sh`. Two processes (publisher and subscriber), reliable, keep
last 10, volatile, 200 messages at 100 Hz per run, 3 runs per cell, under
`flock /tmp/rclemel-heavy.lock`. Latency is from a `CLOCK_MONOTONIC` stamp taken before the
payload is written to the moment the subscriber has its copy (or, for `view`, has read the last
byte in place). **Noisy:** the machine is a shared WSL2 laptop with about 20 other agents; treat
the latencies as orders of magnitude and the copy counts as exact.

Modes, all in C (`bench/zero-copy/bench.c`):

- `ser`: rclemel today. Publish a CDR buffer with `rcl_publish_serialized_message`; take with
  `rcl_take_serialized_message`, then one copy for `em_from_host_bytes`.
- `typed`: `rcl_publish` and `rcl_take` of the C struct, with the copy from and to a `Bytes`.
- `loan`: borrow, one memcpy from the "Emela `Bytes`" into the loan, publish loaned;
  take_loaned, one memcpy out, return the loan.
- `view`: as `loan`, but the subscriber reads in place and copies nothing.

Copies per message (payload-sized, exact; identical in all 3 runs except where a range is given):

| Size | Mode | publish copies, DS off | take copies, DS off | publish copies, DS on | take copies, DS on |
| --- | --- | --- | --- | --- | --- |
| 64 KiB | ser (today) | 2 | 4 | 1 | 3 |
| 64 KiB | typed | 3 | 3 | 2 | 2 |
| 64 KiB | loan | 2 | 2 | 1 | 1 |
| 64 KiB | view | 2 | 1 | 1 | 0 |
| 1 MiB, 4 MiB | ser (today) | 2.2 to 2.6 | 4 | 1 | 3 |
| 1 MiB, 4 MiB | typed | 3.3 to 3.8 | 3 | 2 | 2 |
| 1 MiB, 4 MiB | loan | 2.2 to 2.6 | 2 | 1 | 1 |
| 1 MiB, 4 MiB | view | 2.2 to 2.6 | 1 | 1 | 0 |

"DS off" is the rmw default; "DS on" is `RMW_FASTRTPS_USE_QOS_FROM_XML=1`. The take copies
include the one the mode itself makes (the copy into a `Bytes`); `view` makes none.

One-way latency, p50 in microseconds, the lowest and highest of the 3 runs (noisy):

| Size | DS | ser (today) | typed | loan | view |
| --- | --- | --- | --- | --- | --- |
| 64 KiB | off | 237 to 432 | 265 to 441 | 221 to 435 | 200 to 422 |
| 64 KiB | on | 239 to 433 | 188 to 460 | 195 to 415 | 187 to 382 |
| 1 MiB | off | 12220 to 12852 | 11516 to 11880 | 11186 to 11642 | 11076 to 11538 |
| 1 MiB | on | 996 to 1893 | 544 to 1176 | 424 to 852 | 306 to 645 |
| 4 MiB | off | 14633 to 19460 | 13440 to 43077 | 11045 to 11569 | 10644 to 41406 |
| 4 MiB | on | 3403 to 4057 | 1441 to 2456 | 850 to 1695 | 619 to 1152 |

Every received payload was checked (`bad=0` in all runs). Without data sharing a few runs at
1 MiB and 4 MiB lost up to 11 of 200 messages to keep-last-10 overwrites; with data sharing none
were lost. Raw log: `bench/zero-copy/results-2026-12-20.log` (the same programs, driven by an earlier copy of `run.sh`), 3 repetitions; the first
repetition ran alone, the coordinator then let ordinary builds share the machine, so repetitions
2 and 3 are slower across the board.

### Explaining the numbers

- Copy counts are the interposer's byte totals divided by messages times payload size. Values
  slightly above an integer at 1 MiB and 4 MiB without data sharing come from retransmitted
  fragments.
- Without data sharing, messages above about 64 KiB are fragmented by the shared-memory
  transport and delivered with reliable-protocol round trips, which is why the 1 MiB latency is
  around 10 ms whatever the mode; the copies are not what limits it there.
- With data sharing the payload is not fragmented, and at 1 MiB and 4 MiB the latency follows the
  copy count: at 4 MiB, `ser` (4 copies) is about 2.5 to 3 ms slower than `view` (1 copy), so
  roughly 1 ms per extra 4 MiB copy on this machine. At 64 KiB a copy is a few microseconds and
  the cross-process wake-up (about 0.2 ms) dominates, so all modes look the same.
- The loan cuts the publish side to the one copy out of Emela and the take side to zero
  (`view`) or one (`loan`).
- `ser` with data sharing still costs 1 copy on publish and 3 on take. On the publish side that
  equals the loan path with a copy from Emela, so a publish-side loan buys nothing unless Emela
  can write the message straight into the loan.

### The Emela side

`bench/zero-copy/codec/` builds the CDR bytes of a Blob message in Emela 0.29.1 and decodes the
payload back, K times (native target, whole-process time minus the K = 0 run).

| Run | Time per iteration | Payload copies per iteration |
| --- | --- | --- |
| `bulk`, 1 MiB (encode with `Bytes.concat`, decode with one `Bytes.slice`) | 0.08 to 0.13 ms | 3 (2 in `concat`, 1 in `slice`) |
| `reader`, 1 MiB (decode as `Cdr.reader` does: body slice, then field slice) | 0.11 to 0.21 ms | 4 |
| `bulk`, 4 MiB | 0.1 to 0.9 ms (the K = 0 baseline is 0.19 s, so this is mostly noise) | 3 |
| `perbyte`, 64 KiB (encode only, one `write_u8` per byte, as `Cdr` offers today) | 2.1 to 3.7 ms | 2 |
| `perbyte`, 256 KiB | about 13 to 18 ms | 2 |

A per-element encoder costs about 50 to 60 ms per MiB on encode alone, two orders of magnitude
more than all the copies of the transport put together, and the cost is allocation (one `Bytes`
and one list cell per byte), not copying. With one `Bytes` field the Emela side is a few tenths
of a millisecond per MiB, the same order as the transport.

## How an Emela value can relate to a loan

### Within Emela 0.29.1 (no language change)

A loan is C memory, so Emela only ever holds a handle to it. The lifetime question disappears if
a loan never outlives one synchronous `Port` operation:

- Publish: `publish_loaned(slot, parts)` in C does borrow, a memcpy of each part at its offset,
  and `rcl_publish_loaned_message`, all inside one external call. `Port` operations never
  suspend, so no other task can run between borrow and publish, and a failure returns the loan
  with `rcl_return_loaned_message_from_publisher` before the call returns.
- Take: `take_loaned(slot)` in C does `rcl_take_loaned_message`, copies the bytes Emela asked for
  into the returned `em_bytes`, and returns the loan before it returns.

Costs per message: publish 1 copy (from the Emela `Bytes`), take 2 copies (C `malloc` plus the
runtime import), against 4 and 6 today (3 and 5 with data sharing). The catch is the message
trait: `encode` returns one `Bytes`, so building it already costs `Bytes.concat`. A loan path
needs either a plain-message trait whose encoder writes fields at offsets, or an external that
takes the fields as separate `Bytes` arguments.

This is worth building only together with data sharing and a `Bytes`-field codec, and only for
plain types: images and point clouds in `sensor_msgs` have a `header` with a string and
unbounded `data`, so they are not plain and `can_loan` is false for them. Fixed-size custom
types are the only users.

### Proposal for Emela (needed for real zero-copy)

1. **Host-filled `Bytes`.** `em_bytes_alloc(size_t n) -> (em_ref, uint8_t *)` for host functions:
   the runtime allocates a `Bytes` object and hands the host its writable bytes, and the host
   returns that object. Removes the copy in `em_from_host_bytes` on every take (today's path
   included), not only for loans.
2. **One-copy `Bytes.concat`.** Size the parts first and allocate the result once
   (`em_bytes_concat` grows an `em_buf` and then copies it again). Halves the encode copies of
   every message today. A runtime change only.
3. **Scoped foreign byte views.** A boundary type such as `@external view type Loan` that Emela
   reads and writes through `Bytes`-like operations (`get`, `slice` into a new `Bytes`,
   `set_bytes(offset, Bytes)`), whose capability cannot leave the `with` that opened it (the same
   E4405 rule the entity handlers rely on), and whose release calls the host. Then a subscription
   could decode fields straight from the loan, and a publisher could encode into it, which is the
   only way to reach zero copies on both sides.

Item 1 and 2 are small runtime changes with no new syntax. Item 3 is a language feature and the
only one that makes loans worth their API cost.

## Gotchas

- `ROS_DISABLE_LOANED_MESSAGES=1` turns `can_loan` off for publishers, but
  `rcl_borrow_loaned_message` still succeeded in the probe. Check `can_loan` before borrowing.
- In one process, `rcl_take_loaned_message` returned the very pointer the publisher borrowed
  (intra-participant delivery), so a single-process probe does not show inter-process behaviour.
- `RMW_FASTRTPS_USE_QOS_FROM_XML=1` also drops rmw's other defaults (synchronous publish mode,
  `PREALLOCATED_WITH_REALLOC` history). With the variable set, `./verify.sh` (ROS_DOMAIN_ID=72) passed on
  this branch's base: the tests, the native build and the smoke runs with `std_msgs/String`
  (unbounded) and `add_two_ints` services under both executors.
- Lyrical's rmw_fastrtps also has "buffer fields" (`rosidl_buffer_backend_registry`,
  `has_buffer_fields` in `publisher.cpp`), a newer mechanism for large buffers with pluggable
  backends. Not investigated here; it may be a better fit than loans for unbounded data.

## Decisions for the user

1. Enable data sharing for rclemel users now? It needs no code: set
   `RMW_FASTRTPS_USE_QOS_FROM_XML=1` (in `run.sh`, or documented). It cuts copies on both sides
   and large-message latency by an order of magnitude in these runs. The cost is leaving rmw's
   own QoS defaults behind.
2. Build the 0.29.1 loan path (handles inside synchronous `Port` calls) for plain types, or wait
   for the Emela changes? My recommendation is to wait: first add `write_bytes`/`read_bytes` to
   `Cdr` (phase 4 needs them anyway), then propose items 1 and 2 to Emela, and revisit loans when
   item 3 is on the Emela roadmap.
3. File the Emela proposal (items 1 to 3) upstream?

## Files

- `bench/zero-copy/probe.c`: can loans be used, and does the CDR body equal the struct.
- `bench/zero-copy/bench.c`, `bench/zero-copy/memcount.c`, `bench/zero-copy/run.sh`: the
  two-process benchmark and the copy counter.
- `bench/zero-copy/zc15_msgs/`: the throwaway fixed-size interface package.
- `bench/zero-copy/codec/`: the Emela codec timing.
- `bench/zero-copy/results-2026-12-20.log`: the raw output behind the tables.
