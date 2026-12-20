# Zero-copy and loaned messages (#15)

Research for issue #15: where rclemel copies message bytes today, what Emela 0.29.1 allows at the
C boundary, whether loaned messages work on Lyrical with Fast DDS, and how an Emela value could
relate to a loaned buffer. No code path in `src/` changes with this document. The probes are
throwaway and live under `bench/zero-copy/` so the numbers can be rerun.

## 要約（日本語）

- **前提の訂正。** publish の境目（Emela → C）ではコピーは起きていない。`Bytes` 引数はランタイムの
  バッファをそのまま `const uint8_t *` で渡しており、シムも `msg.buffer = data` で rmw に渡す。
  コピーは Emela 側の `Bytes.concat`（2 回）、rmw/Fast DDS の中（publish で 2 回、受信で 3 回）、
  受信側の `em_from_host_bytes`（1 回）と `Cdr.reader` の `Bytes.slice`（2 回）で起きていて、
  1 MiB のメッセージは端から端まで約 10 回コピーされる。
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
  1 MiB の遅延の中央値は既定の約 12 ms から、今の経路のままで 1.6〜1.8 ms、loan で
  0.5〜0.8 ms、loan を直接読むと 0.55〜0.6 ms に落ちた（騒がしい共有機での参考値）。
  `RMW_FASTRTPS_USE_QOS_FROM_XML=1` は data sharing 以外の既定（同期 publish など）も変えるため、
  対照を 2 つ取った。data sharing だけを切ると既定と同じ数字に戻り、同期 publish のまま
  data sharing を入れると改善が残った。効いているのは data sharing である。
  `RMW_FASTRTPS_USE_QOS_FROM_XML=1` の下でも `verify.sh` の各段（試験・ビルド・smoke）は全部通った
  （終了コードではなく各段の出力で確認）。
- **Emela 側の符号化が支配的になりうる。** `uint8` を 1 要素ずつ `Bytes` にして組み立てると、1 MiB あたり
  50〜115 ms かかる。transport の全コピーより桁違いに大きい。バイト列のフィールドは `Bytes` のまま 1 回で
  書く・読む API（`write_bytes`/`read_bytes`）が先に要る。
- **Emela 0.29.1 のままでできる最小の経路：** loan を slot 表のハンドルにし、`Port` の同期操作の中で
  borrow → `Bytes` を書き込む → publish、take_loaned → 必要な範囲だけ `Bytes` にコピー → return を
  終える。待ち（suspend）を挟まないので寿命の問題は生じない。ただし今の `Message` トレイトの
  ように `encode` が 1 つの `Bytes` を組み立てるなら、得はほぼない（受信で 1 回減るだけ）。
  フィールドを loan の位置へ直接書く形にすると publish 1 回、受信 2 回まで減る。
- **本当のゼロコピーには Emela 本体の拡張が要る。** (1) ホストが書き込める `Bytes` を確保する
  API（受信のコピー 1 回減）、(2) `Bytes.concat` を 1 回のコピーにする、(3) 外部メモリを
  `with` の範囲だけ読み書きできる「借用ビュー」型。提案は末尾。
- **結論：** 今回は調査と計測のみで、`src/` への実装は入れない（マージしない）。次の一手の候補と
  決めてほしい点は「Decisions for the user」に書いた。

## Where the copies are today

The path for one message of N payload bytes, with a codec that keeps a byte array as one `Bytes`
field. Counts are payload-sized copies, measured with an `LD_PRELOAD` interposer on `memcpy`,
`memmove`, `mempcpy` and their `_chk` variants (`bench/zero-copy/memcount.c`), not read from code.
They are lower bounds: copies inside glibc (`realloc` moving a block), and copies the compiler
inlines, are not seen.

Publish (`Publisher.publish` -> `Rcl.publish` -> `rclem_slot_publish`):

| Step | Where | Copies |
| --- | --- | --- |
| Encode | `Cdr.finish` calls `Bytes.concat` (`src/rcl/cdr.emel:26`); the runtime's `em_bytes_concat` grows an `em_buf` and then copies it into the result | 2 |
| Boundary | `rclem_slot_publish(v0, em_bytes_data(v1), em_bytes_len(v1))` in the generated `main.c`; a `Bytes` parameter is borrowed (`emela.h`), and the shim sets `msg.buffer = data` (`src/rcl_shim.c:956`) | 0 |
| rmw + Fast DDS | `rcl_publish_serialized_message`: copy into the writer's payload, then `SharedMemTransport::send` copies into the segment (backtrace in the probe) | 2 (1 with data sharing) |

Take (`rclem_slot_take` -> `Rcl.take` -> `Message.decode`):

| Step | Where | Copies |
| --- | --- | --- |
| rmw + Fast DDS | transport -> reader history -> `rcl_take_serialized_message` buffer | 3 (2 with data sharing) |
| Boundary | `em_from_host_bytes` does `em_str_from(data, len)` and `free(data)` (runtime, `emela.h`: "The runtime copies a returned one") | 1 |
| Decode | `Cdr.reader` slices the body (`src/rcl/cdr.emel:65`), and each field read slices again (`take`, `cdr.emel:143`) | 2 |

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
  (`publisher.cpp:245-256`; `subscription.cpp:684-689` for the static type support rclemel uses, `412-417` for dynamic type support). Without data sharing a loan saves the
  rmw serialization step only; the shared-memory transport still copies on both sides. With the
  variable set, Fast DDS' default (data sharing AUTO) applies and the loan is real zero-copy.
  The ROS QoS (history, depth, reliability, durability) is still applied on top of the XML
  defaults.
- Only rmw_fastrtps_cpp is installed on this machine; iceoryx and Zenoh rmws were not tested.

## Measurements

Rerun with `~/bin/rclemel-exclusive bench/zero-copy/run.sh bench 200 3` and
`bench/zero-copy/run.sh codec`; the raw output is `bench/zero-copy/results/` (a wrapper added the `codec rep` and load headers
and the `*_DONE` markers). Two processes
(publisher and subscriber), reliable, keep last 10, volatile, 200 messages at 100 Hz per cell,
3 repetitions, run alone through the machine's exclusive lock. Latency runs from a
`CLOCK_MONOTONIC` stamp taken just before the mode writes its payload until the subscriber
has taken, checked and (for loans) returned the sample; for `view` the check runs in place. Every received payload is
checked at every 4093rd byte and the last one; no run had a bad payload. **Noisy:** the machine is
a shared WSL2 laptop (1-minute load 0.1 to 0.8 at the start of each configuration, other agents' runs kept out by the exclusive lock). Treat latencies as orders of magnitude.

Modes, all in C (`bench/zero-copy/bench.c`):

- `ser`: rclemel today, minus the encode. Publish a CDR buffer that already exists with
  `rcl_publish_serialized_message` (the 2 `Bytes.concat` copies of the encode are not in the
  latency); take with `rcl_take_serialized_message`, then one copy for `em_from_host_bytes`.
- `typed`: `rcl_publish` and `rcl_take` of the C struct, with the copy from and to a `Bytes`.
- `loan`: borrow, one memcpy from the "Emela `Bytes`" into the loan, publish loaned;
  take_loaned, one memcpy out, return the loan.
- `view`: as `loan`, but the subscriber reads in place and copies nothing.

QoS configurations (`run.sh`, `profiles/`):

- `default`: rmw's own QoS, which turns data sharing off.
- `xml`: `RMW_FASTRTPS_USE_QOS_FROM_XML=1`, Fast DDS defaults (data sharing AUTO).
- `xml-ds-off`: the XML path with data sharing off, synchronous publish and
  `PREALLOCATED_WITH_REALLOC`, which are rmw's settings.
- `xml-ds-sync`: data sharing on, with rmw's synchronous publish and
  `PREALLOCATED_WITH_REALLOC`.

The controls isolate data sharing. `xml-ds-off` reproduces `default` in every cell, both copies
and latency. `xml-ds-sync` reproduces `xml`. So the gain comes from data sharing and not from
the other defaults that `RMW_FASTRTPS_USE_QOS_FROM_XML=1` drops. An earlier `xml-ds-sync` with
`PREALLOCATED` history (not `_WITH_REALLOC`, `profiles/aborted-ds-preallocated.xml`) aborted a
bench process with Fast CDR's `NotEnoughMemoryException` (seen in the subscriber's stderr); that
run is kept in `results/bench-aborted.txt`.

Payload-sized copies per message, publish / take. They are lower bounds (see above), and the take
side is divided by the messages actually received:

| Mode | 64 KiB, DS off | 64 KiB, DS on | 1 MiB and 4 MiB, DS off | 1 MiB and 4 MiB, DS on |
| --- | --- | --- | --- | --- |
| ser (today) | 2 / 4 | 1 / 3 | 2.2 to 2.6 / 4.0 to 4.05 | 1 / 3 |
| typed | 3 / 3 | 2 / 2 | 3.2 to 3.5 / 3.0 to 3.02 | 2 / 2 |
| loan | 2 / 2 | 1 / 1 | 2.2 to 2.3 / 2.0 to 2.03 | 1 / 1 |
| view | 2 / 1 | 1 / 0 | 2.2 to 2.3 / 1.0 to 1.05 | 1 / 0 |

"DS off" is `default` and `xml-ds-off`, which agree. "DS on" is `xml` and `xml-ds-sync`, which
agree exactly. The take copies include the one the mode itself makes into a `Bytes`.

One-way latency, p50 in microseconds, the lowest and highest of the 3 repetitions:

| Size | Config | ser (today) | typed | loan | view |
| --- | --- | --- | --- | --- | --- |
| 64 KiB | default | 282 to 405 | 389 to 428 | 354 to 443 | 361 to 412 |
| 64 KiB | xml | 237 to 362 | 304 to 378 | 261 to 374 | 242 to 380 |
| 1 MiB | default | 12369 to 12530 | 12024 to 12078 | 11578 to 11818 | 11485 to 11677 |
| 1 MiB | xml-ds-off | 12236 to 12394 | 11922 to 11985 | 11612 to 11736 | 11100 to 11536 |
| 1 MiB | xml | 1795 to 1833 | 902 to 1022 | 514 to 763 | 553 to 624 |
| 1 MiB | xml-ds-sync | 1635 to 1741 | 979 to 1096 | 682 to 814 | 563 to 612 |
| 4 MiB | default | 14907 to 15983 | 12922 to 19048 | 11234 to 11561 | 10714 to 11117 |
| 4 MiB | xml-ds-off | 14704 to 16676 | 12919 to 18319 | 11339 to 11777 | 10675 to 10920 |
| 4 MiB | xml | 3294 to 3414 | 2267 to 2338 | 1347 to 1765 | 700 to 1234 |
| 4 MiB | xml-ds-sync | 3323 to 3359 | 2116 to 2253 | 1510 to 1562 | 795 to 1114 |

With data sharing off, 4 MiB runs lost up to 11 of 200 messages (0 to 11) to keep-last-10 overwrites. The
p50 is over the messages that arrived, which flatters those cells. With data sharing on, nothing
was lost.

### Explaining the numbers

- With data sharing on, latency at 1 MiB and 4 MiB follows the copy count. At 4 MiB, `ser`
  (4 copies) is 2.1 to 2.7 ms slower than `view` (1 copy), so about 0.7 to 0.9 ms per extra
  4 MiB copy on this machine. At 64 KiB a copy takes a few microseconds, and the cross-process
  wake-up (0.2 to 0.4 ms) dominates, so all modes look alike.
- With data sharing off, the 1 MiB and 4 MiB latency is about 11 to 19 ms in every mode, so copies
  are not what limits it. The transport sends the payload through `SharedMemTransport::send`
  (backtrace from the interposer, `ZC15_BT`). The rest is a hypothesis, not measured: large
  samples are fragmented and delivered with reliable-protocol round trips. The same hypothesis
  covers the fractional publish copy counts, which would then be retransmitted fragments.
- The loan cuts the publish side to the one copy out of Emela and the take side to zero (`view`)
  or one (`loan`). `ser` with data sharing still costs 1 copy on publish and 3 on take. On the
  publish side that equals the loan path with a copy from Emela, so a publish-side loan buys
  nothing unless Emela can write the message straight into the loan.

### The Emela side

`bench/zero-copy/codec/` runs K iterations on the native target. These runs shared the machine
(load 3 to 7), so they are noisier than the bench. Time per iteration is the
whole-process time minus the K = 0 run of the same size, over 3 repetitions. Each iteration is:

- `bulk`: build the CDR bytes as `Bytes.concat([header, stamp, payload])` and take the payload
  back with one `Bytes.slice`. This is what a codec with `write_bytes`/`read_bytes` would do.
- `reader`: the same, but slicing the body first and then the field, as `Cdr.reader` does.
- `perbyte`: build the parts list with one 1-byte `Bytes` per payload byte, as `write_u8` would
  without its alignment bookkeeping, then `Bytes.concat` and one `Bytes.slice`. It also calls
  `Bytes.to_list(payload)` on every iteration.

| Run | Time per iteration | Payload copies per iteration |
| --- | --- | --- |
| `bulk`, 1 MiB | 0.14 to 0.20 ms | 3 (2 in `concat`, 1 in `slice`) |
| `reader`, 1 MiB | 0.16 to 0.29 ms | 4 |
| `bulk`, 4 MiB | not resolvable (the K = 0 run alone varies by 0.15 s) | 3 |
| `perbyte`, 64 KiB | 3.2 to 7.2 ms | 2 counted |
| `perbyte`, 256 KiB | 14 to 24 ms | 2 counted |

So a per-element byte codec costs about 50 to 115 ms per MiB. That is 70 to 230 times the
3 copies of today's path with data sharing (about 0.2 ms per MiB per copy, from the 4 MiB row
above).
With one `Bytes` field, the Emela side costs about 0.15 to 0.3 ms per MiB, the same order as the
transport. The 1-byte appends of `perbyte` are under the interposer's 1024-byte threshold, so
where its time goes (allocation, list traversal, copying) is not measured.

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

Costs per message, counted the same way on both sides (with data sharing on, and with a codec
that keeps the payload as one `Bytes` field):

| | today (serialized) | loan, `encode` still builds one `Bytes` | loan, fields written at offsets |
| --- | --- | --- | --- |
| publish | 2 (`concat`) + 1 (rmw) = 3 | 2 (`concat`) + 1 (into the loan) = 3 | 1 (into the loan) |
| take | 2 (rmw) + 1 (import) + 2 (`Cdr.reader`) = 5 | 1 (C `malloc`) + 1 (import) + 2 (`Cdr.reader`) = 4 | 1 + 1 = 2, fields sliced in C |

So a loan only pays when the message is not first assembled into one `Bytes`: that needs either
a plain-message trait whose encoder writes fields at offsets through the external, or an external
that takes the fields as separate `Bytes` arguments. With the trait as it is, the gain is one
copy on the take side.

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
  `PREALLOCATED_WITH_REALLOC` history). With the variable set, every step of `./verify.sh` (ROS_DOMAIN_ID=72)
  succeeded on this branch's base, judged from each step's output and not from the script's
  exit code: `emela check`, 29 tests on each target, the native build, the shim warnings, and the
  smoke runs with `std_msgs/String` (unbounded) and `add_two_ints` services under both executors
  (`results/verify-xml-qos.txt`).
- Lyrical's rmw_fastrtps also has "buffer fields" (`rosidl_buffer_backend_registry`,
  `has_buffer_fields` in `publisher.cpp`), a newer mechanism for large buffers with pluggable
  backends. Not investigated here; it may be a better fit than loans for unbounded data.

## Decisions for the user

1. Enable data sharing for rclemel users now? It needs no code: set
   `RMW_FASTRTPS_USE_QOS_FROM_XML=1` (in `run.sh`, or documented). It cuts copies on both sides
   and large-message latency by an order of magnitude in these runs, and the controls show that
   data sharing is the cause. The cost is that every other rmw default is left behind. A narrower
   alternative is an XML profile like `profiles/xml-ds-sync.xml`, which keeps rmw's synchronous
   mode and history policy and only turns data sharing on.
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
- `bench/zero-copy/profiles/`: the Fast DDS XML profiles of the two controls.
- `bench/zero-copy/results/`: the raw output behind every table (probe, bench, codec, the aborted
  run, and the `verify.sh` run with `RMW_FASTRTPS_USE_QOS_FROM_XML=1`).
