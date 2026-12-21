# Where rclemel's time goes, what C buys, what Emela could do (#31)

## 要約

- 測った条件：WSL2（20 コア、約 20 の作業が同居）。数字はすべて NOISY。ただし主な比較は callgrind の命令数（負荷に左右されない）と malloc の回数で行い、時間は `rclemel-exclusive` の下で 5 回ずつ交互に測った中央値（負荷 1 分平均 0.9〜1.7）。
- 時間の大半は割り当て。`Rcl.Cdr` の encode・decode では、perf の標本の約 6 割が `em_alloc`・`em_free`・`malloc`・`free`。フィールドごとに `Bytes` を作り（malloc とコピー）、4 バイトを読むのにもリストを作っていた。
- この PR の直し（rclemel 側、試験つき）：
  - `Cdr.Reader` をその場で読む形にした。Twist の decode 985 → 452 ns、malloc 20 → 0。float64[1000] の decode 159 → 80 µs。
  - C から回す形の返信（`Driven.reply`）で、ペイロードを通す `append`・`concat` を 3 回から 1 回にした（実際のコピーは `concat` 1 回につき 2 回なので、少なくとも 5 回が 2 回になる）。64 B 419 → 332 ns、64 KiB 46.8 → 20.8 µs、1 MiB 1037 → 79 µs。
  - 書き込み側は #69 がすでに直している（Twist の encode 1574 → 697 ns）。この PR と #69 は `cdr.emel` で衝突するが、解き方は単純（下に記載）。
- C にすると何倍か：float64[1000] で、直したあとの Emela に比べ encode 32 倍・decode 16 倍速い（3.8 µs と 5.1 µs）。ただし Emela の値（`List[Float]`）は 1 要素ずつ C に渡すしかない（`Array` を外部関数に渡せない、E5204）。失うもの：js と `TestRos` での試験（JS 版を別に書かない限り）、型の保証（ハンドルは `Int64` のポインタ、`uses {}` は嘘になる）、codec を 2 言語で生成する手間。
- 1 往復の時間（100 Hz、64 B と 64 KiB）は、rcl だけのエコーも rclemel のどの形も中央値 500〜890 µs で、ばらつきの範囲が重なり差は測れない。今の律速は DDS の配送と WSL でのスレッドの起床で、rclemel の層ではない。rclemel の差が効くのは大きいメッセージと要素の多い配列。
- 1 MiB の受信では、コピーそのものより page fault が重い（1 回 437 µs、うち fault 480 回）。glibc の malloc の設定を変えると 52 µs になる。プロセス全体のメモリの持ち方を変えるので、入れるかは相談事項。
- Emela 側の原因は 9 件を下にまとめた（起票はしていない。どれを報告するか決めてほしい）。

## Method

| | |
|---|---|
| Machine | WSL2, kernel 6.18.33, 20 cores, 31 GB, shared by about 20 agents |
| Builds | Emela 0.29.1 native, `cc -O2` for timings; `-O2 -g -fno-omit-frame-pointer` for perf and callgrind |
| perf | 7.0.14, unpacked from Ubuntu's `linux-perf` deb into the home directory (no sudo). WSL exposes no hardware counters, so only `cpu-clock:u`; `perf_event_paranoid=2` hides kernel time, including DDS futex and SHM work. libc has no symbols, so `memcpy` and `memset` show as addresses |
| callgrind | Valgrind 3.26, unpacked the same way. Instruction counts (Ir) do not depend on load. Each case runs with N and 2N iterations; the difference over N removes start-up. Ir of bulk copies is not proportional to time, so copies are judged by wall time |
| mallocs | an `LD_PRELOAD` counter of `malloc` calls, same N/2N difference |
| Time | `main bench cost <case> <n> <iters>` (`src/bench/cost.emel`), ns per iteration from CLOCK_MONOTONIC around the loop. Each case is run 5 times, alternating the builds under `~/bin/rclemel-exclusive`. Median and range below. 1-minute load 1.5 to 1.7 (first run) and 0.9 (reply rerun). NOISY |
| End to end | #63's `bench/run.py --scenarios rtt --sizes 64,65536 --repeats 5`, 100 Hz, 200 samples per cell, no pinning, load 0.02 to 0.83. Callgrind of the echo nodes during a 100 Hz, 600-sample ping |

Every case prints a checksum of what its loop produced (`f64_dec` sums the decoded lengths, `twist_dec` checks a field), and the encoders' checksums agree across builds.

Builds compared: **before** is `feat/bench` plus the cost cases; **reader+reply** is this PR; **+#69** is this PR merged with `feat/cdr-writer-alloc`.

## 1. Where the time goes

### Rcl.Cdr

| Case | Build | Ir | mallocs | `em_alloc` | Time, median (range) |
|---|---|---|---|---|---|
| Twist encode (6 float64) | before | 33.3k | 20 | 218 | 1574 ns (1561-1599) |
| | +#69 | 14.9k | 1 | 118 | 697 ns (689-704) |
| Twist decode | before | 23.9k | 20 | 131 | 985 ns (973-991) |
| | reader | 10.7k | 0 | 31 | 452 ns (443-462) |
| float64[1000] encode | before | 5.55M | 3004 | 35 per element | 260 µs (257-265) |
| | +#69 | 2.32M | 1 | 18 per element | 122 µs (111-167) |
| float64[1000] decode | before | 4.07M | 3003 | 23 per element | 159 µs (157-162) |
| | reader | 1.96M | 0 | 7 per element | 80 µs (79-82) |

The cost is linear in the element count (100 to 100000 elements checked in one unalternated run): about 260 ns per element to encode and 160 ns to decode before the fixes.

perf (before): `em_free` 31-37 %, `em_alloc` 22-24 %, libc `malloc` and `free` 6-8 %, then `em_bytes_from_list`, `List.map` and `List.reverse` (the `le32` lists), `em_ishr`/`em_ishl`. Every scalar write made a `Bytes` from a list and appended it (three mallocs per float64). Every read sliced its bytes (a malloc and a copy), turned them into a list, reversed it and folded it; `Cdr.reader` also copied the whole body once.

What is left after the fixes is the runtime's object churn. After the reader change, a float64 read still costs 7 `em_alloc` and 8 calls of `em_bytes_get`, each returning a boxed `Some`; perf shows `em_free` 42 %, `le32_at` 14 %, `em_alloc` 12 %, `em_bytes_get` 11 %, `em_ishl` 4 %. After #69 a float64 write costs 18 `em_alloc` (one list cell per byte plus the records), and `em_bytes_from_list` is 14 %.

### The Bytes boundary

| Case | Time, median (range) | Ir | mallocs |
|---|---|---|---|
| External returns 64 KiB (the take path) | 1877 ns (1851-1887) | 132k | 2 |
| The same malloc, fill and free in C alone | 835 ns (825-851) | 68k | 1 |
| `Bytes.slice(b, 4, n)` of 64 KiB | 1016 ns (1004-1036) | 66k | 1 |
| External returns 1 MiB | 437 µs (434-441) | | |
| The same in C alone | 14.6 µs (13.8-15.5) | | |

Publish is zero-copy: a `Bytes` argument is a pointer into the runtime's string. Take copies twice: rmw grows a malloc'd buffer, then `em_from_host_bytes` copies it and frees it. At 64 KiB the runtime's copy costs about 1 µs. At 1 MiB it costs 420 µs, and the copy is not the reason: `perf stat` counts 480 page faults per call against 0.5 in the C loop. Each 1 MiB string is a fresh mmap that glibc gives back on free. With `GLIBC_TUNABLES=glibc.malloc.mmap_threshold=8388608:glibc.malloc.trim_threshold=134217728` the same case takes 52 µs and faults once per run (3 alternating runs, not under the exclusive lock). The old 1 MiB reply had the same cause: 1037 µs, 240 µs with the tunables.

### Idle to busy

`Subscription.take` drains the topic before it parks, so a busy topic creates no task per message. The cost of going idle and back is one park and one wake:

| Case | Time | Ir | mallocs |
|---|---|---|---|
| `suspend fn` completed in place | 133 ns (130-135) | 2353 | 2 |
| `suspend fn` woken through the event loop (`em_after(0)`) | 574 ns (568-584) | 4449 | 5 |

In the ROS echo at 64 B, `rclem_slot_park` costs 402 Ir per park. The real wake comes from a DDS thread and goes through the kernel, which perf cannot see here. Next to the 500-790 µs round trip it does not show.

### One C-driven call

From callgrind of `main driven bench_echo_raw` at 64 B, per message: the export call costs 9.9k Ir. Of that, the launch (`em_run`'s root and fiber, outside the generated thunk) is about 1.05k, copying the sample in and the reply out is 113 and 285, and building the reply is 7.1k. At 64 KiB the call took 536k Ir. The payload went through the copy in, one `append` and two `concat`s in `Driven.reply`, and the copy out. Each `concat` copies twice (into a growing buffer, then into the result), so that is at least seven copies. This PR leaves one `concat` (section 3).

### End to end

Round trip through each echo node, 100 Hz, median over 5 repeats of each repeat's p50 (range), and the echo's CPU:

| Size | rcl | rclcpp_raw | rclcpp | driven_raw | driven | events | waitset |
|---|---|---|---|---|---|---|---|
| 64 B p50 µs | 602 (400-776) | 576 (514-667) | 574 (421-754) | 555 (414-690) | 501 (466-680) | 689 (505-757) | 786 (499-868) |
| 64 B CPU % | 4.0 | 3.5 | 4.0 | 3.5 | 3.5 | 5.0 | 5.0 |
| 64 KiB p50 µs | 648 (506-716) | 651 (511-795) | 834 (528-887) | 885 (617-981) | 788 (689-990) | 684 (533-819) | 588 (538-883) |
| 64 KiB CPU % | 4.0 | 4.0 | 5.0 | 7.0 | 5.5 | 4.5 | 4.5 |

Losses were 0 in all 70 cells.

Every range overlaps the `rcl` floor's: no measurable difference. The floor itself, a C loop of `rcl_take_serialized_message` and `rcl_publish_serialized_message`, takes 600 µs, so the limiter is DDS delivery and thread wake-up on this WSL, not any layer above rcl. CPU is in 0.5 % steps over a 2 s window and mostly the processes' idle DDS threads.

Per message at 64 B (callgrind, user space only), the Events echo spends 37.4k Ir in rcl take (three calls per message, two of them empty), 14.4k in rcl publish, 8.1k decoding and 21.8k encoding the benchmark's `Stamped` (a hand-written codec, not `Rcl.Cdr`), 0.1k in the boundary copy and 0.4k parking. The whole process, DDS threads included, spends 196k. So Emela's own work is about 15 % of the process's user instructions, and almost all of it is the codec.

What follows for users: at small sizes and 100 Hz, rclemel costs the same as rclcpp on this machine. The codec matters for large arrays (float64[1000] took 260 µs to encode before #69, about half the round trip) and for anything near 1 MiB (the page faults above).

## 2. What C buys

`f64c_*` is the same float64[] encoding written in C behind an `Int64` handle: Emela passes one element per call (`List[Float]` cannot cross, see Emela cause 8). `f64_floor` is the same C codec fed from a C `double[]`, with no Emela value at all.

| float64[1000] | Emela before | Emela after (#69 + reader) | C codec, one call per element | C alone |
|---|---|---|---|---|
| encode | 260 µs | 122 µs | 3.8 µs (3.4-4.1) | 0.8 µs round trip (0.78-0.82) |
| decode | 159 µs | 80 µs | 5.1 µs (5.0-5.3) | |
| Ir encode / decode | 5.55M / 4.07M | 2.32M / 1.96M | 66k / 138k | 35k round trip |

C is 32 times faster to encode and 16 times faster to decode than the fixed Emela codec. Most of what is left in the C column is building and walking the Emela list, one call per element.

What moving the codec to C loses:

- **Tests without ROS on js.** `Rcl.Cdr` and every codec run under `emela test --target js` and on `TestRos`. A C codec runs on native only, unless a JS twin is written and kept in step, as `cdr_float.mjs` is for the four float bit casts.
- **Type guarantees.** The handle is an `Int64` pointer: a freed or wrong handle is undefined behaviour, not a type error. The externals must be `uses {}` for a codec to stay pure, which is untrue of a mutable buffer. Field order and alignment live in C, out of reach of Emela's checks.
- **One generator becomes two.** #5's generator (#61) would emit C and JS next to the Emela types.

A middle way keeps the codec in Emela and moves only bulk sequences: a `float64[]` kept as `Bytes` in the message type, with C or Std accessors. That is a type-shape decision for #5 and #61.

## 3. What this PR changes in rclemel

- `Cdr.Reader` keeps the whole encoding and reads at a position. No `Bytes` is made per field; strings are sliced once. Twist decode 985 → 452 ns, float64[1000] decode 159 → 80 µs, mallocs to 0. Error messages and offsets are unchanged; The first four tests in `test/cdr_reader_test.emel` pin truncation, the header check and negative int32, and pass on the old Reader too. The fifth pins a string length near 2^31. The bound check is written `n > size - pos` so it cannot wrap. An independent review caught the wrapping form in an earlier commit of this PR. With it, the old Reader returned a wrong empty string and the first in-place Reader could panic on the next read.
- `Driven.reply` collects every piece and makes one `Bytes.concat`, instead of an `append` and two `concat`s per payload. Bytes on the wire are the same (`driven_test` pins them). The gain is larger than the copies removed: at 64 KiB and above, each intermediate buffer is past glibc's mmap threshold and faults its pages in (cause 9).

| Reply of one message | before | this PR |
|---|---|---|
| 64 B | 419 ns (410-428) | 332 ns (322-335) |
| 64 KiB | 46.8 µs (46.6-48.6) | 20.8 µs (20.4-22.4) |
| 1 MiB | 1037 µs (1031-1042) | 79 µs (78-80) |
| Ir, 64 B / 64 KiB | 8.6k / 404k | 7.1k / 139k |
| mallocs | 6 | 3 |

  A first version with nested `List.flatten` cost 25 % more than before at 64 B (10.7k Ir, 462 ns); the fold replaced it.
- `main bench cost` (this document's cases) next to #63's `main bench codec`.

#69 changes the Writer the same way. The two branches conflict in `cdr.emel`'s helpers: keep #69's Writer, this PR's Reader, and drop both `le32` and `from_le32`. That merge passes the 48 tests and gives the "+#69" rows above.

## 4. Emela compiler and runtime causes

Not filed upstream. Each one has a repro to paste into a test file and the number measured here.

1. **Every small value is a heap object.** Tuples, records, `Option`s and closures go through `em_alloc` and `em_free` with a reference count. Returning `(Int, Reader)` from a read allocates. After every `Bytes` was gone from the Reader, a float64 read still made 7 allocations and `em_free` was 42 % of the profile. Repro: `fn step(i: Int) -> (Int, Int) { (i, i + 1) }` in a loop of 10^6 and count `em_alloc` under callgrind. Asks: scalar replacement of tuples and records that do not escape, or returning them in registers.
2. **`Bytes.get` returns a boxed `Option` through an out-of-line runtime call.** 8 `em_bytes_get` calls per float64 read, 11 % of the profile. Repro: sum `Bytes.get(b, i)` over a 1 MiB `Bytes`. Asks: an inlined unchecked or default-valued read, or `Bytes.u32_le(b, i)` and friends.
3. **Integer shifts are runtime calls.** `em_ishl`/`em_ishr` are functions in `emela_runtime.c`, with range checks, even for a constant count: 6-8 calls per float64, 3-4 % of the profile. Repro: `Int.shift_left(x, 8)` in a loop. Ask: inline them in `emela_runtime.h`, folding the check when the count is a constant.
4. **No way to build `Bytes` without a `List[Int]`.** The only constructors are `from_list`, `append`, `concat` and `encode_utf8`. #69's Writer still makes one list cell per byte, 18 allocations per float64. Ask: a byte builder, or `Bytes` writes of little-endian scalars.
5. **No float bit casts in Std.** Every float goes through a `uses {}` external (`cdr_float.c`, `.mjs`). Cheap per call, but it is why a pure codec needs host code on every target.
6. **`Bytes.slice` copies, and `Bytes.concat` copies twice.** `concat` writes into a doubling buffer and then copies it into the result (`em_buf_finish`). Slicing 64 KiB costs 1 µs and a malloc. The old Reader paid this per field and once per message. Asks: slices that share the parent's bytes; a `concat` that sizes the result first and writes once.
7. **A `Bytes` returned by a host function is copied, then freed.** `em_from_host_bytes` copies the malloc'd buffer instead of adopting it: about 1 µs per 64 KiB on every take. Ask: let the runtime take ownership of the buffer.
8. **Externals cannot take `Array` or `List` (E5204).** A C codec gets an Emela sequence one element per call (section 2). Ask: pass an `Array[Float]` or `Array[Int]` as a pointer and a length, read-only, like `Bytes`.
9. **Large strings are mmapped and unmapped on every allocation.** 480 page faults per 1 MiB take, 437 µs; 52 µs with glibc's mmap and trim thresholds raised. The runtime could keep large blocks, or set the thresholds at start. Repro: `main bench cost take_copy 1048576 1000` with and without `GLIBC_TUNABLES`.

Each C-driven call also makes a new root and fiber (`em_run`, about 1.05k Ir). That is small next to the 7.1k of the reply it builds, so it is not listed.

## Decisions for the user

- Which of the nine causes to file at emela-lang/emela.
- Whether rclemel should raise glibc's malloc thresholds at start (for example with `mallopt` in the shim's context init). It makes 1 MiB messages about 8 times cheaper to take, and lets the process keep up to the trim threshold of freed memory.
- Whether #5's generated types should keep numeric sequences as `Bytes` (section 2) instead of `List[Float]`.

## Rerun

```sh
./run.sh build
target/emela/native/main bench cost twist_dec 0 200000      # one case; see src/bench/cost.emel
~/bin/rclemel-exclusive python3 bench/run.py --profile smoke --scenarios rtt --sizes 64,65536 --repeats 5
```
