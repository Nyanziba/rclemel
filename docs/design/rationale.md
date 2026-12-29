# Candidate C: ROS 2 as Emela effects

Files: `usage.md` (the caller's view, copied from checked code), `rclemela/` (a Pome: `src/rcl.emel`,
`src/rcl/{interface,qos,cdr,sim}.emel`, `src/rcl_shim.h`, `src/rcl_shim.c`, messages, examples,
`test/`), `rclemela/verify.sh` (what was run, section "Verification").

## Problem

rclemela needs rcl coverage (context, node, publisher, subscription, timer, service, client, QoS,
shutdown) and an executor, for a language whose foreign code can only ever *complete a waiting
task* (no callbacks, E5201; no Array, E5204; `em_complete_*` once per task, from any thread; every
other `em_*` call on the runtime thread only). rcl, for its part, reports readiness either from a
blocking `rcl_wait` (one thread, one context) or from rmw callbacks on DDS threads that hold an rmw
mutex and may fire synchronously inside the setter. Timers are not middleware events at all. The 16
hard constraints of grounding.md follow from those two facts; the current code also has one context
per node and a static error buffer, both of which must go. The non-obvious part is not the C
plumbing but the shape a Emela programmer meets: Emela already has the vocabulary of ROS
(handlers with init/release are entity lifetimes, `with` nesting is destruction order, Task.Group is
spin, a handler swap is a test double), and the design question is how much ROS-specific API is
left once that vocabulary is used.

## Usage (caller's view)

Full programs in `usage.md`. The essentials:

```emela
fn main() {
  with Process(), Rcl(executor: Events), Node(name: "listener", namespace: "/") {
    with chatter = Subscription[StringMsg](topic: "chatter", qos: Qos.keep_last(10)) {
      Listener.listen(chatter)          # Rcl.each(chatter, |msg| console.print_line(...))
    }
  }
}
```

```emela
@test
fn listener_prints_what_it_hears() {
  (_, lines) = State.run([], || {
    Rcl.simulate(|| {                   # TestRos + TestClock: no ROS, any target
      ros <- Ros
      clock <- Clock
      with TestConsole, Node(name: "listener", namespace: "/") {
        with chatter = Subscription[StringMsg](topic: "chatter", qos: Qos.keep_last(10)), feed = Publisher[StringMsg](topic: "chatter", qos: Qos.keep_last(10)) {
          with tasks = Task.Group() {
            tasks.start(|| Listener.listen(chatter))
            feed.publish(StringMsg(data: "one"))
            feed.publish(StringMsg(data: "two"))
            clock.sleep(10)
            ros.shutdown()
          }
        }
      }
    })
  })
  assert lines == ["I heard: [one]", "I heard: [two]"]
}
```

Switching executors is one `with` item: `Rcl(executor: Events)`, `Rcl(executor: WaitSet)`,
`TestRos` (via `Rcl.simulate`). Concurrency is `Task.all([|| Rcl.each(left, ...), || Rcl.each(right,
...), || Rcl.every(tick, ...)])` with shared `State`.

## Shape

Three layers, each owning one decision.

1. **User effects** (`Rcl`): `Ros` (shutdown), `NodeScope`, `Publish[M]`, `Subscribe[M]`, `Tick`,
   `Serve[Q, A]`, `Call[Q, A]`; errors `Shutdown`, `RclError`, `CdrError`; loops `each`, `every`,
   `serve`. Node logic is written against these capabilities and nothing else.
2. **Entity handlers, one implementation for every context**: `Node`, `Publisher[M: Message]`,
   `Subscription[M]`, `Timer`, `Service[Q, A]`, `Client[Q, A]`. Pure Emela, generic over the message
   trait; each requires `Port`, `Wait` and `NodeScope` *by name*, so it binds statically to the
   innermost context and node of the `with` it is opened in. init opens, release closes; the
   capability cannot leave its `with` (E4405), so use-after-close cannot be written.
3. **The middleware port**: the effect `Port`, a synchronous data plane (`take`, `publish`,
   `take_request`, `send_request`, `take_response`, `fire`, ...), and the effect `Wait`, the only
   suspension points: `wait(slot, key)`, and `wait_server(slot)` for a service to appear. `Port` has
   no suspending operation, so it is Immediate: a function that uses only it runs with no task
   switch. Two handlers implement both: `Rcl` (C) and `TestRos` (Emela over the pure `Rcl.Sim`
   world). `Rcl` also implements `Ros`, so the context handler *is* the executor. Both effects are
   public, with `Slot` opaque, for layers built on `Rcl` (the `Ros` module, ros-api.md).

Data structures first. Emela side: `Slot(raw: Int64)` and `NodeId(raw: Int64)` are
generation-tagged indices into a process-wide C slot table (never pointers); `World` is an immutable
value in `State[World]`. C side (`rcl_shim.h`): `rclem_slot` (the rcl entity, its readiness source,
its `rclem_waiter`, client calls), `rclem_waiter` (`_Atomic(em_task*) task`, `atomic_int pending`),
`rclem_ctx` (one `rcl_context_t`, steady clock, optional wait thread with its wait set and guard
condition). The dominant access pattern, "message arrives, waiting task resumes, takes everything
that is there", is: DDS thread `notify` (store pending, exchange task) -> runtime delivers ->
`take` loop of synchronous calls -> `park` only when empty. A busy topic allocates no task per
message.

Load-bearing decisions:
- **The executor is a handler** (per the user brief: effects-first). There is no executor object,
  no `spin`, no callback registry: the Emela scheduler dispatches; the handler decides only where
  wake-ups come from. Hides the readiness machinery entirely behind one `with` item.
- **Pull, take-until-empty, one park primitive.** Every exactly-once / cancel / shutdown argument is
  made once, for `park_on` (rcl_shim.h, "The wake word"), instead of per event kind.
- **Shutdown is closing, not cancelling**: like `QueueClosed`, every pending and later operation
  fails `Shutdown`; the loops treat it as end of stream; `main` returns normally (verified: exit 0
  on SIGINT under both executors).
- **The test double is a middleware, not a mock**: `TestRos` routes topics and services in memory
  on virtual time, so tests feed inputs by publishing and read outputs by subscribing or from the
  world, through the same API, and multi-node tests are ordinary.
- **Messages are Emela values with Emela codecs** (`trait Message { type_name, encode, decode }`,
  `Rcl.Cdr`); only CDR `Bytes` cross into C. Phase 4 generates the same impls.

Invariants in types: entity lifetime and destruction order (with nesting, E4405); a request can
only be answered by the service that received it (`Incoming[Q]` is capability-bound to `Serve`);
message type of every entity (`Publisher[StringMsg]`); QoS is explicit on every entity; `Slot` is
opaque outside `Rcl`. Runtime checks: stale handle (generation; a wait on one means the entity was
closed and fails with `Shutdown`), second concurrent waiter on one entity (defect), mismatched
request/response pair (`RclError` at open).

Interface depth: the public surface is a capability effect and a handler for each kind of entity,
the loops over them (`each`, `every`, `each_event`, `serve`), a few errors, `Qos`, the `Message`
trait and `simulate`. Behind it: rcl/rmw lifetimes, type support lookup by name (dlopen),
service (de)serialization through introspection, request-id correlation, wait-set ownership,
signal handling, keepalives, CAS arbitration, the simulated graph. Nothing a caller must coordinate
takes more than one call.

Deliberately not done: callbacks; an rclemela message queue; a ROS executor object; per-entity
priorities; multi-consumer subscriptions; parameters that change at run time; ROS (sim) time.

**Parameters: out of scope for phases 1+2, then a `Parameters` effect.** rcl has no parameter API
(parameters are a client library feature: six services per node over `rcl_interfaces` types, plus
YAML/`-p` overrides that rcl only parses). With the generated `rcl_interfaces` types (#5) they are
an effect: `Rcl.with_parameters` keeps a pure `Rcl.ParamStore` in `State` and provides `Parameters`
through a handler, so `Rcl.param` and the service tasks change one store, and every operation is
Immediate (a read and the set after it see no other task in between). The services are ordinary
service slots served by tasks of its own group, as `Ros.on` serves a subscription. `Ros.run`
opens it for its node, as rclcpp starts the services for every node. The first read declares a
parameter, so a node that only reads its configuration shows it to `ros2 param` with no extra code,
and reading again returns the current value instead of failing as a second rclcpp
`declare_parameter` does. A check on a set is a pure function: it runs inside the Immediate set,
and needs no effects of its own. Sim time (`use_sim_time`) is a parameter that rclemel does not
declare yet; timers are on the steady clock until then.

## Synthesis decision

*Filled in by arena.*

## Hard constraints (grounding.md)

1. rcl never calls Emela: C only ever calls `em_complete_int` (rmw callback, wait thread, signal
   relay) or registers on the runtime thread. No `@export`, no callbacks.
2. Exactly once: a parked task is completed only by the winner of an exchange/CAS on
   `waiter.task`; an unpublished task only by `park_on` itself; cancel and shutdown go through the
   same CAS (`park_on`, `cancel_cb`, `request_shutdown` in rcl_shim.c).
3. Only `em_complete_*` off the runtime thread: `em_after`/`em_on_cancel` are called in `park_on`
   *before* the task is published (so no foreign thread can have completed it), and in runtime
   callbacks (`timer_ready_cb`, `server_poll_cb`, `keepalive_cb`).
4. Keepalive: every park registers `em_after(2^40 ms)` before publication; completion removes it.
5. One external call and task per wait; and no wait at all while data is there.
6. rmw callbacks only signal: `on_rmw_event` = lock-free lookup + `notify` (clients: wake every
   parked call under `calls_lock`). No take, no setter, no user code.
7. Callback state outlives the entity: the slot is complete before the setter (which may fire on
   the spot and only sets `pending`); `user_data` is a handle; chunks are never freed; close clears
   the callback first and bumps the generation.
8. Take until empty: every entity handler loops `take` -> `wait`; rmw counts are ignored.
9. One wait set per context, owned by the wait thread, sharing nothing (its own guard condition).
10. One context: `Rcl` is one `rcl_context_t`; every node and wait set in it uses it (current
    one-context-per-node removed).
11. Wait-set fallback: `attach_readiness` starts the wait thread lazily when a setter returns
    `RCL_RET_UNSUPPORTED`; `WaitSet` uses it for everything.
12. Boundary data: Int64 handles, Int statuses, Bool, String, Bytes, one `@external type Context`.
13. Failures are values: statuses and empty Bytes; error text in `_Thread_local` storage captured at
    the failing call and read by the next external on the same thread; wait-thread errors in the
    context.
14. Emela on one thread; DDS, wait and relay threads touch only atomics, C state and
    `em_complete_int`.
15. SIGINT/SIGTERM: handler writes to a self-pipe; the relay thread calls `request_shutdown`, which
    completes every waiter with SHUTDOWN and triggers the wait set's guard condition; a second
    signal restores SIG_DFL and re-raises.
16. Pinned: Pome `emela = "0.29.3"`; emela.h prototypes and 12.6 semantics; Fast DDS 3.6.3 /
    rmw_fastrtps_cpp 9.4.11 behaviour relied on (setter may call back synchronously; clearing the
    callback takes the listener mutex) is named in rcl_shim.h.

## Design axes

1. Wake granularity: one parked task per waiting task (per entity; per call for clients), zero on
   the fast path; no `wait_any`. Cancellation and backpressure then come from Task.Group and pull.
2. Readiness source: the user's choice of handler. `Events` = rmw callbacks, per-entity fallback to
   the wait thread on UNSUPPORTED; `WaitSet` = one wait thread, interest-based membership (an entity
   is in the wait set only while a task is parked on it, so unconsumed data never spins it).
3. Completion channel: direct `em_complete_int` from foreign threads with CAS claim and keepalive.
   No per-entity pipes (the only pipe is the signal self-pipe, read by a C thread).
4. Timers: always rcl timers (state, `rcl_timer_call_with_info` on the runtime thread). Wake-up by
   a timerfd armed from `time_until_next_call` (Events, ns; taken from candidate A) or by the wait
   set (WaitSet). Priority: none promised between entities; ties resolve in arrival order (Events
   inbox FIFO; WaitSet completes timers first within one wake, taken from candidate B). A busy
   subscription or service yields once every 32 takes (burst cap, taken from candidate A). Programs
   that need ordering express it (a Semaphore, one loop over several entities).
5. Context scope: one `Rcl` handler = one context, normally one per process; nesting allowed (a
   separate context and participant), entities bind to the innermost by name. Shutdown order is the
   with nesting: entities (callback cleared, wait set left, fini), nodes, then the context (signals
   detached, wait thread joined, `rcl_shutdown`, `rcl_context_fini`).
6. Backpressure: pull; the QoS history is the only buffer. Per-message concurrency is opt-in (start
   handlers in a Task.Group, bound with a Semaphore); `each`/`serve` are sequential.
7. Cancel/complete race: CAS claim in C. Shutdown completes outstanding waits with the value
   SHUTDOWN, which handlers raise as the typed `Shutdown` error; cancel completes with CANCELLED
   (discarded by the runtime).
8. Message representation: CDR Bytes at the boundary; typed Emela values via `trait Message` and
   Emela codecs (`Rcl.Cdr`, with two `uses {}` host helpers for IEEE-754 bit casts, which Emela 0.29
   lacks).
9. Service serialization: in the C shim, introspection-allocated structs + `rmw_serialize` /
   `rmw_deserialize` (one extra copy). Server: the request header round-trips through Emela as
   opaque bytes (no C table). Client: correlation by sequence number in C; every parked call is
   woken and the first to run drains for all (a lone woken call can be interrupted before it runs,
   which would strand the others); cancelled calls are freed and their late responses dropped.
10. Build/generator: consumer-side generation from the `rosidl_interfaces` ament index into pure
    Emela Pomes (works with binary distro packages); colcon-emela writes `[replace]` paths; details
    below.

## Phases 3 and 4: module map and what phases 1+2 fix now

| Unit | Contents | Phase |
|---|---|---|
| Pome `rclemela` (ament package of the same name) | `Rcl`, `Rcl.Interface`, `Rcl.Qos`, `Rcl.Cdr`, `Rcl.Sim`, `rcl_shim.c`; installed to `share/rclemela/emela/` with an `emela_packages` ament resource | 1-3 |
| `rosidl_generator_emela` | a consumer-side generator: reads `share/ament_index/resource_index/rosidl_interfaces/<pkg>` and `share/<pkg>/**/*.idl`, writes one Pome per ROS package (`src/lib.emel` = all its msg/srv types + `impl Message` + codecs on `Rcl.Cdr`) | 4 |
| `colcon-emela` | package type for `package.xml` + `Pome.toml`; generates interface Pomes for dependencies, writes `[replace] "<path>" = { path = ".../share/<pkg>/emela" }` into the built Pome, runs `emela build --target native` with rcl flags (today's `run.sh`), installs the executable; `colcon test` = `emela test` | 3 |
| optional ament-native generator | a `rosidl_generate_idl_interfaces` extension that emits the same Pome when message packages are built from source | 4+ |

Decisions phases 1+2 already make so the API does not change: the `Message` trait shape; naming
(ROS name in PascalCase, `Msg` appended only when it would shadow a Prelude type, services as
`<Name>Request` / `<Name>Response`, underscores dropped because Emela type names cannot have them);
one Emela module per ROS package with the package's PascalCase name (`StdMsgs`,
`ExampleInterfaces`), which is also the root name of the generated Pome, so `import StdMsgs.{...}`
survives the switch; type support found by name at run time (dlopen, as `ros2 topic` does), so
generated Pomes are pure Emela with no `@external` and need no `[external] allow` (only `rclemela`
does); codecs in Emela so generated types run under `emela test` on js.

## Tradeoffs accepted

- We accept a 1 ms virtual delivery latency and polling in `TestRos` (each idle waiter wakes once
  per virtual ms) in exchange for a test double that is pure Emela, interruptible, deterministic and
  runs on every target. (Emela 0.29 has no dynamic wake primitive a handler can create per entity;
  stored `resume` continuations are not interruptible, so a group ending would stall.)
- We accept one task allocation per idle-to-busy transition in exchange for a single wake protocol
  and structured cancellation; under load the cost per message is one synchronous external call.
- We accept a second copy on the service path (typed struct <-> CDR) because rcl has no serialized
  service API.
- We accept that `Shutdown` appears in the `fails` of entity operations in exchange for shutdown
  that every waiting task observes, including ones that are not in a group.
- We accept a single consumer per subscription (a second concurrent waiter is a defect).
- We accept a few status constants mirrored by hand between `rcl_shim.h` and `rcl.emel`.

## Alternatives considered

- **Entities as handler members of the context** (`with sub = node.Subscription(...)`, like
  `Semaphore.Permits`): would make the test double a pure handler swap without a port. Lost: user
  effects cannot have generic handler members (an inner handler cannot declare type parameters,
  E1213), so every entity would be untyped `Bytes`; and inner handlers cannot read the outer
  handler's fields.
- **A push executor in Emela** (`Rcl.spin([on(sub, f), every(t, g)])` over one `wait_any`): the
  classic callback model, deterministic and sequential. Lost on depth: it is a second programming
  model next to Emela's tasks, effect operations cannot take effectful callbacks so it must be plain
  functions with their own registry, and cancellation and lifetimes stop being structural.
- **Per-entity test handlers** (`TestSubscription`, `TestPublisher`): every `with` in a test would
  differ from production. One private port means only the context item changes.
- **Shutdown as interruption** (`Rcl.run(|| body)` cancelling the tree): needs a wrapper around
  every program and gives tasks outside a group no way to notice; the `QueueClosed` precedent is
  closer to how Emela programs already end loops.

## Open questions and risks

- emela 0.29.1 bug found: on the native target, monomorphisation fails for a `loop` that captures
  `self` of a generic handler (worked around by copying `self.slot` out). Report upstream?
- The parenthesized multi-line `with (...)` of spec 8.3 is not implemented in 0.29.1; nodes with
  many entities get long lines or nested withs until it is.
- Lock order rmw listener mutex -> `calls_lock` -> `em_inbox_lock`: no cycle passes through the
  shim's locks (TSan under stress.sh, and `em_inbox_lock` is a leaf). rmw_fastrtps has a lock-order
  cycle of its own (reader mutex and `on_new_message_m_`) whenever an on-new-data callback is
  registered; it has not hung a run without TSan (PR #1).
- Is a single consumer per subscription acceptable, or should `take` serialize concurrent takers?

## Verification

Ran on the WSL machine (ROS 2 Lyrical, emela 0.29.1+2ab6892) in `/tmp/arena-rclemela-c/`, script
`rclemela/verify.sh`:

- `emela check`: 0 errors, 0 warnings.
- `emela test --target js`: 11/11 pass (codecs, simulated routing, ticker, listener with
  TestConsole, service round trip across two nodes, client timeout, fusion on virtual time).
- `emela test --target native` with no ROS headers or libraries on the compiler line: 11/11 pass
  (the rcl shim is never compiled for tests).
- `./run.sh build` (native, linked against rcl): builds; `gcc -fsyntax-only -Wall -Wextra` on
  `rcl_shim.c`: clean.
- Smoke over real Fast DDS (`ROS_DOMAIN_ID=57`, SHM), stopped with SIGINT: ticker -> listener under
  Events/Events, WaitSet/WaitSet and both mixed: 5 messages heard each, both processes exit 0;
  add_two_ints server (Events and WaitSet) <- client: `Result of add_two_ints: 5`, exit 0; client
  with no server: `Task.timeout` fires after 1 s ("did not answer in time"), exit 0; SIGINT while a
  client sits in `wait_for_service`: the wait resolves with `Shutdown`, handled, exit 0.
- Since then, on `design/effects-first` (PR #1, numbers there): `stress.sh` puts load on the wake
  protocol (cancels racing completions, SIGINT mid-stream, a backlog beside a timer) and found the
  `ws_leave` hang; a TSan build under it reports no lock cycle through the shim; `faults.sh` drives
  the `rcl_wait` failure and the `context_start` unwind by fault injection.
- Since then (#20): `faults.sh` makes the setters return `RCL_RET_UNSUPPORTED` by fault injection
  (Fast DDS supports every setter, and it is the only RMW installed). Events then serves
  subscriptions, services and clients from the wait thread: a listener hears a talker, a call is
  answered, reopening subscribers keep taking, and the wait thread is finalized at the end.
  `leaks.sh` found no leak at exit (`EMELA_LEAK_CHECK`, LeakSanitizer) over open/close cycles on
  Events, WaitSet and the fallback. memcheck is not in it: on this WSL a busy process under valgrind
  often never takes SIGINT (and vgdb cannot attach), so its runs end killed; the runs that did end
  reported only two blocks lost once inside the first `rcl_node_init` (rmw_fastrtps). `leaks.sh`'s
  growth check found that a call cut by its timeout was freed only when its response arrived, so a
  client calling a missing server grew without bound (`sweep_calls`, from the pre-merge review of
  #3, fixed the same thing; the growth check now guards it).
