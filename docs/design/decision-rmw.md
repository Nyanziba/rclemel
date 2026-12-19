# Decision: an RMW in Emela (#18)

## 要約（日本語）

- **推奨は B（`Port` の下に置くもう 1 つの handler）。A（`rmw_emela`）は今は作らない。**
- A は、rmw の約 100 個の C 関数を、rcl や DDS の任意のスレッドから同期的に呼ばれる形で実装する必要がある。Emela 0.29 は C から Emela を呼び返せず（E5201）、export は呼ぶたびに別の launch で状態を持てず待てない（16.7.6、E5202）。runtime は 1 スレッドで、その状態はプロセスに 1 つの static 変数。A を作っても中身はほぼ C になり、「Emela で書いた RMW」にならない。
- B の中では、**他の ROS node と話す必要があるなら Zenoh を Emela で書く**のがよい。Std.Tcp（client のみ）だけで `rmw_zenohd` に client としてつなげるので、C を 1 行も書かずに `rmw_zenoh_cpp` の node と話せる見込み（推測、未試作）。RTPS は UDP とマルチキャストが要り、std に無いので C が要る。仕様も実装も Zenoh より大きい。
- 話す必要がないなら、今は作らない。同じプロセスの中は #16、プロセスの間は Fast DDS の共有メモリで足りる。
- **ユーザーに決めてほしいこと**：(1) 新しい通信層で他の ROS node と話す必要があるか。(2) 「プロトコルを Emela で書くこと」自体が目的か、C ライブラリ（zenoh-pico）を包むのでもよいか。(3) ホストで `rmw_zenohd`（router）を動かす前提でよいか。(4) WSL の Lyrical に `rmw_zenoh_cpp` を入れてよいか。

## Evidence labels

Each claim carries one label.

- **[measured]**: a number or behaviour that this document's author observed by running something.
- **[read]**: read in a source file, spec or doc. The source is named.
- **[guess]**: an inference or an estimate. Nobody has checked it.

## The question

Issue #18 asks whether the communication layer under rclemel can be written in Emela, and names two shapes.

- **A. `rmw_emela`.** A real RMW implementation, loaded by rcl through `RMW_IMPLEMENTATION=rmw_emela`, so rclcpp and rclpy nodes can use it too.
- **B. An Emela transport under `Port`.** A third handler next to `Rcl` and `TestRos`. Only rclemel programs use it. It speaks RTPS, Zenoh, or an Emela-only protocol such as shared memory.

The two differ in who calls whom. In A, rcl calls into the transport from its own threads. In B, the transport is an Emela handler, and Emela code calls it.

## What an RMW must provide

`rmw_implementation` loads an RMW by name and resolves 97 functions through `RMW_INTERFACE_FN`, plus `rmw_init` and a few prefetched symbols [read: `ros2/rmw_implementation`, branch `lyrical`, `rmw_implementation/src/functions.cpp`]. They cover init and shutdown, nodes, publishers, subscriptions, services, clients, guard conditions, wait sets, events, the graph queries (`rmw_get_topic_names_and_types`, `rmw_count_publishers`, and so on), serialization, loans, content filters and network flow endpoints.

Three of those contracts decide whether Emela can implement them [read: `ros2/rmw`, branch `lyrical`, `rmw/include/rmw/rmw.h`]:

- `rmw_wait` blocks the calling thread until an entity is ready or the timeout passes. The executor of rclcpp calls it from its own thread.
- `rmw_publish` is thread-safe. "Publishers are thread-safe objects, and so are all operations on them except for finalization." Any thread of the client library may call it at any time.
- `rmw_subscription_set_on_new_message_callback` and its siblings hand the RMW a C function pointer, which the RMW calls from its own threads when data arrives.

Every rmw call is synchronous and returns a result to the caller on the caller's thread.

## What Emela 0.29 allows

- C cannot hold an Emela function. An external that takes or returns a callback is E5201 on native [read: emela spec v0.29.2, `targets/native.md` 16.7.4].
- An exported fn is called by C, and each call is its own launch. It cannot suspend (E5202). Calling it from another thread is unspecified. Calling it while a launch runs on the same thread is a defect [read: `targets/native.md` 16.7.6]. Launches share no Emela state [read: `language/12-external.md` 12.7]. C-driven mode (`docs/design/c-driven.md` on `feat/c-driven`) is built on exactly these rules.
- Only `em_complete_*` may be called off the runtime thread. Every other `em_*` call aborts there [read: `language/12-external.md` 12.6].
- The runtime is one set of file-scope statics: the current fiber, the timer and fd registrations, the allocator bins, the inbox, and one `em_runtime_thread` set by `em_loop_init` [read: `crates/emela-codegen-c/src/emela_runtime.c` at tag v0.29.2, lines 135, 2287, 2998-3037, 3139]. A process has one Emela runtime.
- A native build always emits `main`. There is no library output [read: `c-driven.md`, "How C gets `main`"]. An RMW is a shared library that rcl loads with `dlopen`.

## Option A: `rmw_emela`

To meet the rmw contracts, A needs Emela code that a foreign thread calls synchronously and that returns a value. 0.29 has one way to come close.

1. A C thread, started by `rmw_init`, calls one export, `rmw_emela_serve`. That launch never returns. It loops on a blocking external `next_request()` and answers each request through another external. Blocking externals are plain C calls, so the loop needs no Async and avoids E5202 [guess: not compiled].
2. Every rmw function is C. It puts a request in a queue, then blocks on a condition variable until the Emela loop answers.
3. `rmw_wait`, guard conditions, the graph cache, type support (rcl hands the RMW a C or C++ message plus its type support, so C must serialize it to CDR first) and all thread safety stay in C.

This design has four problems.

- **Little of it is Emela.** The Emela part is a request loop. The hard parts of an RMW (waits from many threads, callbacks, the graph cache, serialization of C++ messages) are C [guess].
- **It rests on undefined ground.** It needs a shared-library build of an Emela program, which 0.29 does not have. The emitted C would have to be compiled with `-fPIC -shared` and its `main` renamed [guess: untried]. The loop cannot use timers or tasks, because the export cannot suspend.
- **One process, one runtime.** An rclcpp process that loads `rmw_emela` cannot also run an rclemel node in Emela, because both would need the single runtime [read: `emela_runtime.c`, above].
- **It doubles a working path.** rclemel already reaches DDS through rcl and `rmw_fastrtps_cpp`. A gives rclcpp users nothing they lack.

A becomes reasonable once Emela has kept callbacks that C may post from any thread (open question 18.1 #38, which `c-driven.md` sketches for rclemel) and a library output. Neither is promised for a version [read: `spec/open-questions.md`, rows 13 and 38].

**Effort.** Three to six person-months for a subset that passes `test_rmw_implementation`, most of it in C, plus the shared-library work in emela [guess].

## Option B: a handler under `Port`

`Port` and `Wait` are already the contract a transport must meet. `Port` has 16 operations, none of which suspends (open, close, publish, take, the service and client calls, timers, `matched`, `taken_at`). `Wait` has two suspending ones (`wait`, `wait_server`) [read: `src/rcl.emel`, lines 152-190]. A new handler implements those 18 operations, and every entity handler, every node, the `Ros` layer and the examples run on it unchanged. That is the same argument that made `TestRos` cheap [read: `docs/design/rationale.md`, "Shape"].

Three transports fit there.

### B1. RTPS (DDS wire protocol)

RTPS discovery (SPDP) sends UDP multicast, and data usually goes over UDP unicast. Emela's std has TCP client sockets only: `Std.Tcp` offers `connect`, `read`, `write`, `upgrade_tls` and `close`, and no UDP and no listening socket [read: emela spec v0.29.2, `library/api.md`, `[api.std.tcp]`]. So B1 needs a C shim for sockets before any protocol work.

The protocol is large. A DDS peer that Fast DDS accepts needs SPDP and SEDP discovery, parameter lists, reliable writers and readers (HEARTBEAT, ACKNACK, GAP), DATA_FRAG for messages above one datagram, QoS matching and the ROS 2 type naming. For scale, Cyclone DDS's RTPS core, `src/core/ddsi/src`, is 89 C files and 2.9 MB [measured: GitHub tree API, `eclipse-cyclonedds/cyclonedds` master, sum of blob sizes]. These are bytes, not lines, and they include features beyond a minimal peer.

**Effort.** Three to six months for a best-effort and reliable pub/sub subset that talks to `rmw_fastrtps_cpp`, not counting services [guess].

### B2. Zenoh, to talk to `rmw_zenoh_cpp`

`rmw_zenoh_cpp` maps ROS 2 onto Zenoh. These are the facts an Emela peer must match [read: `ros2/rmw_zenoh`, branch `lyrical`, `docs/design.md`]:

- A Zenoh router runs on the host (`ros2 run rmw_zenoh_cpp rmw_zenohd`, `tcp/[::]:7447`). Sessions connect to it over TCP for discovery. Data then goes peer to peer between sessions.
- A topic is the key expression `<domain_id>/<fully_qualified_name>/<type_name>/<type_hash>`, for example `0/chatter/std_msgs::msg::dds_::String_/RIHS01_df66...`. The type hash is the REP-2016 hash that rosidl generates.
- The graph is a set of liveliness tokens, one per node and per entity, of the form `@ros2_lv/<domain_id>/<session_id>/<node_id>/<entity_id>/<entity_kind>/...`, with the QoS encoded in the key.
- Payloads are CDR. Each `put` carries a 33-byte attachment: sequence number, source timestamp and a 16-byte GID.
- Services are Zenoh queryables and `get`, with the same attachment. TRANSIENT_LOCAL uses Zenoh's advanced publisher and subscriber (a publication cache).

The Zenoh protocol is smaller than RTPS. zenoh-pico's protocol, session, transport and net code is 69 C files and 0.71 MB, and the whole of its `src` is 176 files and 1.7 MB including the platform layers [measured: GitHub tree API, `eclipse-zenoh/zenoh-pico` tag 1.10.2]. I did not find a wire specification apart from the implementations. The Rust crates `commons/zenoh-protocol` and `commons/zenoh-codec` (79 files, 0.55 MB) are the closest thing [measured: GitHub tree API, `eclipse-zenoh/zenoh` main].

B2 has one property no other option has. A Zenoh session in **client mode** opens one TCP connection to the router and sends everything through it. `Std.Tcp` is enough for that, so B2 needs no C at all. The same handler would then also run on the js target (`node:net`) and under WASI sockets, where `Std.Tcp` exists too [read: `[api.std.tcp]`]. Client mode costs one hop through the router for every message [guess: the router forwards client traffic, it is not peer to peer].

Prior art shows that a small C client can join an `rmw_zenoh` graph. `rmw_zenoh_pico` is an RMW for micro-ROS on zenoh-pico that "is able to connect the rmw_zenoh layer" through the router at `127.0.0.1:7447`. Its README also says that it does not yet support graph-cache information [read: `esol-community/rmw_zenoh_pico` README]. A web search turned up reports that the liveliness-token layout follows `rmw_zenoh` with no compatibility promise, and that a wrong QoS field in the token changed reliability matching [guess: from search snippets of `ros2/rmw_zenoh#580` and `PX4/PX4-Autopilot#28288`, pages not read].

Two gaps in rclemel show up at once.

- `trait Message` has `type_name`, `encode` and `decode`, and no type hash [read: `src/rcl/interface.emel`]. B2 needs the REP-2016 hash in every key expression, so the generator (#5) must emit it, or the hand-written messages must carry it.
- A `publish` that writes to a TCP connection waits, because `Tcp.write` is a `suspend fn`, and `Port.publish` is a `fn`. A handler can keep `fn publish` by putting each sample in a `Queue` with `try_offer` (not a suspension point, and it drops the sample when the queue is full, as KEEP_LAST does) and draining the queue from a writer task [read: `language/11-concurrency.md` 11.10]. See [decision-suspend-publish.md](decision-suspend-publish.md).

**Effort** [guess, all three]:

| Scope | Estimate |
|---|---|
| B2 with a C shim over zenoh-pico or zenoh-c (the Zenoh library in C, the mapping in Emela, the wake protocol of `rcl_shim.c`) | 1 to 3 weeks |
| B2 in pure Emela, client mode, best-effort and reliable pub/sub with VOLATILE durability | 4 to 8 weeks |
| Add services, TRANSIENT_LOCAL (advanced pub/sub) and the full graph (`ros2 node info`) | another 4 to 8 weeks |

### B3. Emela-only shared memory

Between rclemel processes on one host, a ring buffer in shared memory is the lightest transport. Emela has no `mmap` and no atomics, so the ring and its wake-ups are C, behind the same wake protocol as `rcl_shim.c` [read: `library/api.md` has no shared-memory API]. Inside one process, #16 (intra-process delivery) does the same job with no copy at all. Across processes, Fast DDS already uses its shared-memory transport on one host (the smoke tests ran with SHM) [read: `rationale.md`, "Verification"], and `rmw_zenoh_cpp` has an opt-in SHM mode [read: `rmw_zenoh` README, "Zenoh Shared Memory"].

B3 pays off only if the measurements of #17 show the DDS path between processes as the bottleneck, which matters for #43. **Effort.** Two to four weeks [guess].

## Comparison

| | A `rmw_emela` | B1 RTPS | B2 Zenoh (pure Emela) | B2 Zenoh (C shim) | B3 SHM |
|---|---|---|---|---|---|
| Talks to rclcpp nodes | yes, as their RMW | yes, over DDS | yes, through `rmw_zenoh_cpp` | yes | no |
| C needed | most of it | sockets | none | the Zenoh library | ring and wake-ups |
| Emela changes needed | callbacks, library output | none | none | none | none |
| Fits rclemel's design | no: second entry path | yes | yes | yes | yes |
| Runs on js target | no | no | yes [guess] | no | no |
| Effort [guess] | 3 to 6 months | 3 to 6 months | 4 to 8 weeks | 1 to 3 weeks | 2 to 4 weeks |
| Main risk | undefined runtime behaviour | size of protocol | token layout drifts with `rmw_zenoh` | none new | no reason to exist yet |

## Recommendation

**Do not build A now.** It needs two Emela features that do not exist, it would be mostly C, and it gives ROS users nothing new. Revisit it when emela settles 18.1 #38.

**If Emela nodes must talk to other ROS nodes over the new transport, build B2 in pure Emela, in client mode.** It is the one option where the protocol itself is Emela, it needs no change to Emela, and its first milestone is easy to check: an rclemel talker that `ros2 topic echo /chatter` hears under `RMW_IMPLEMENTATION=rmw_zenoh_cpp`. Start with best-effort and reliable pub/sub, VOLATILE, no services. Keep `Port` as it is (see [decision-suspend-publish.md](decision-suspend-publish.md)).

**If interop is not required, build nothing yet.** #16 covers one process. Fast DDS SHM covers one host. Let #17 show a need first.

**Skip B1.** It needs C for sockets anyway, it is the biggest protocol, and rclemel already speaks DDS through rcl.

## Questions only you can answer

1. Must Emela nodes talk to non-Emela ROS nodes over the new transport, or is #18 research for its own sake?
2. Is writing the protocol in Emela the point, or is wrapping a C library (zenoh-pico) acceptable? The second is faster and teaches less.
3. Is a Zenoh router (`rmw_zenohd`) on every host acceptable for the robots you target?
4. May I install `ros-lyrical-rmw-zenoh-cpp` on the WSL machine for the interop test? The `lyrical` branch of `ros2/rmw_zenoh` exists [read: GitHub branch list], and binary packages exist for supported distros [read: `rmw_zenoh` README], but I have not checked that the Lyrical apt package is installed or installable there.

## Not verified

- Nothing in this document was compiled or run. Every effort figure is a guess.
- The client-mode routing cost, the js-target claim for B2, and the A-side `rmw_emela_serve` loop are untested.
- The RTPS spec page count and Fast DDS's acceptance rules for a minimal peer were not checked.
