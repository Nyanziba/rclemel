# rclemela grounding: constraints and design axes

Synthesized from explorer-1-emela-runtime.md (E1), explorer-2-rcl-and-current-code.md (E2), explorer-3-prior-art.md (E3) in this directory. Read those for evidence and details.

## Core facts
1. Emela can only be woken, never called: Emela fiber calls `@external suspend fn`, C gets `em_task*`, someone calls `em_complete_*` exactly once (callable from any thread). No callbacks (E5201), no Array (E5204), no exported calls during a launch.
2. rcl readiness: blocking `rcl_wait` (one context, one thread) or rmw on-new-data callbacks (DDS threads, holding an rmw mutex, may fire synchronously inside the setter on the caller's thread). Fast DDS is the only RMW installed and supports all four setters.
3. Timers are not middleware events: rcl timer is state only; fires via wait set or by scheduling from `rcl_timer_get_time_until_next_call`. `em_after` has ms resolution, "now" fixed per loop turn.
4. Closest prior art: rclpy AsyncNode (per-subscription task, rmw callback writes wakeup byte, task takes until empty then waits again; AsyncTimer uses call_later + jump/reset callbacks).

## Hard constraints for any design
1. rcl never calls Emela code; every rcl->Emela edge is "complete a waiting em_task".
2. Each task completes exactly once across completion, cancel, shutdown, error. C-side atomic claim (CAS) arbitrates.
3. Only em_complete_* off the runtime thread; em_after/em_on_*/release externals on runtime thread.
4. Every task held by a non-runtime thread has a live keepalive registration (em_after or fd), else stall -> exit 130.
5. Each delivered event = fresh external call + task (no multi-shot).
6. rmw callbacks only signal: no take, no user code, no setter on same entity inside.
7. Callback state built before setter, outlives entity (clear callback to NULL before free; refcount/deferred free).
8. Take until empty; counts are hints.
9. A wait set has one owning thread, one context, shares no entities.
10. All entities in one executor/wait set share one rcl_context_t; current one-context-per-node must change.
11. Wait-set dispatch must exist as fallback for RCL_RET_UNSUPPORTED.
12. Boundary data: scalars, String, Bytes, opaque @external type handles. Messages as Bytes or handle + explicit release.
13. Externals return failure as values; error text captured per thread (rcutils is per thread), not a static buffer.
14. Emela runs on one thread; parallelism only in C threads, never touching Emela state.
15. Shutdown/SIGINT reaches waiting rcl_wait or runtime via signal-safe mechanism (guard condition / pipe) and resolves every outstanding task.
16. Pin Emela v0.29.1 ABI and Fast DDS 3.6.3 / rmw_fastrtps_cpp 9.4.11 assumptions.

## Gotchas
- Setter can fire synchronously on the runtime thread (completion during the call takes the in-call path).
- Callback holds rmw mutex; em_complete only takes em_inbox_lock (lock ordering believed safe, unverified).
- KEEP_LAST overcount -> empty takes; backlog n>1; cyclone may report 0.
- Foreign-held tasks need keepalive.
- Cancel races completion; pull model (complete with "ready", take afterwards on runtime thread) loses no data.
- Each event costs a task slot + calloc; deliveries batched when scheduler idle or every 16th fairness yield; CPU-bound fiber delays events.
- Timer conflict unresolved: rcl_wait (sub-ms, ROS time via guard condition, needs thread) vs em_after (no thread, ms, manual jump/reset; on_reset setter not thread-safe; no monotonic clock in emela.h).
- No SIGINT handling with rcl_init(0,NULL).
- Services have no serialized rcl API: introspection + rmw_serialize/deserialize in C, one extra copy.
- `ros2 topic echo` empty: hypothesis SHM-only participant vs CLI/daemon default transports in WSL (being tested).
- Handler `resume` capture adds Async (8.7); after resume no suspending call (E4305); `release` may suspend but is not interrupted (11.5); externals callable only inside handlers of their own module via External effect (8.11); handler members inside a handler can't see outer self (observed in current code).

## Design axes (open; candidates must choose and justify)
1. Wake granularity: one pending task per entity (AsyncNode, Task.Group fan-out, natural cancel/backpressure; N slots/keepalives) vs one `wait_any` task per executor (one pending task; Emela-side demux into Queue/Deferred; coupling).
2. Readiness source: wait thread (portable, timers+guard conditions in one place, rebuild/handshake) vs rmw event callbacks (no own thread, lowest latency, Fast DDS quirks, no timers) vs hybrid (callbacks + wait-set fallback; two paths).
3. Completion channel: direct em_complete from foreign thread (CAS + keepalive) vs pipe watched by em_on_readable (fd is keepalive, cancel serialized on runtime thread; O(n) fds per turn).
4. Timer ownership: rcl timers in wait set vs em_after from time_until_next_call vs C TimersManager thread. Plus priority when timer and sub ready together.
5. Context scope: one process-wide Context handler above RclNode vs explicit nestable Context effects. Shutdown order: clear callbacks first, context last.
6. Backpressure: pull (QoS history drops) vs push into bounded C queue (drop policy). Per-message concurrency is a separate knob.
7. Cancel/complete race resolution: CAS claim vs route everything through runtime thread; shutdown completes outstanding waits with defect/value/cancel?
8. Message representation: raw CDR Bytes vs em_complete_handle + field readers + release vs dynamic/introspection messages. Interacts with generator route.
9. Service/client serialization: C shim (introspection + rmw_serialize) vs generated C per type vs Emela-side through handles. Request id correlation in C or Emela.
10. Build/generator (later phases, sketch only): ament-native rosidl_generate_idl_interfaces generator vs consumer-side generation from rosidl_interfaces ament index; colcon-emela plugin + emela_packages ament resource vs Pome + run.sh linking.
