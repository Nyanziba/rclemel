# Arena synthesis (2026-12-19)

Base: C (effects-first; Rcl handler is the executor; private Port effect; CAS park_on; TestRos).
Cross-judge (Grok 4.7 xhigh): C 27, A 23, B 22, D 12. Parent read C usage.md and rcl_shim.c park_on/cancel/notify: agrees.

Grafts (to fold into C by hand):
- A: Events timers via timerfd armed from rcl_timer_get_time_until_next_call (ns, no thread) instead of em_after (ms).
- A: burst cap on consecutive takes (EM_RCL_BURST) for fairness vs timers.
- A: callback lifetime busy counter (signal_put) on top of C's generation check.
- B: on wait-set wake, complete timers before subscriptions.
- Keep C's per-entity fallback on RCL_RET_UNSUPPORTED (reject B's fail-on-create).
Open risk to measure before freezing: C completes em_task from DDS thread under the rmw listener mutex (lock order rmw mutex -> em_inbox_lock). If measured unsafe, switch Events notify to A's "callback only writes an fd" path.
Not taken: D (live path TODO); B's spin/routes model (second programming model).

Emela 0.29.1 native compiler bugs found (upstream candidates):
1. generic handler: `loop` capturing `self` inside an operation fails to compile (A and C hit it).
2. generic handler with a capability field (e.g. `use Queue[M]`) crashes even if unreachable (A).
3. suspend fn with a small by-value record parameter emits invalid C `{0, 0}` (B).
Other: run.sh needs -lrmw_implementation for services (B). A: Emela<->C++ topic interop heard 0 msgs (unexplained).
