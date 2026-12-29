# Layers: the executor and Port layers, chosen from a config

Issue #22 asks whether the way a program runs (its executor, and layers such as record, faults and
timing) can change through configuration alone, with no change to node code. `Rcl.Layers`
(`src/rcl/layers.emel`) is the mechanism. It ships `trace`, `timing` (#33, `src/rcl/timing.emel`),
`record` and `replay` (#23, `record-replay.md`). The fault (#24) layer comes later, as one more case.

## Shape

```text
Config(base: Base, layers: List[Layer])        parsed from JSON before anything opens
  Base   = Real(executor: Executor) | Simulated
  Layer  = Trace(tag:) | Timed(topic:, period_ms:)   closed enum, one case per layer
         | Record(path:) | Replay(path:)

run(config, body)
  Real(executor:) -> with Rcl(executor:) { stack(layers, body) }
  Simulated       -> simulate(layers, body)     = Rcl.simulate(|| stack(layers, body))

stack(layers, body)                             = with Unmeasured { nest(layers, body) }
nest(layers, body)                              recursion over the list, first = outermost
  []                  -> body()
  [Trace(tag:), ..]   -> with Tracer(tag:) { nest(rest, body) }
  [Timed(..), ..]     -> Timing.timed(topic, period_ms, || nest(rest, body))
  [Record(path:), ..] -> Record.recording(path, || nest(rest, body))
  [Replay(path:), ..] -> Record.replaying(path, || nest(rest, body))
```

A layer is a handler of `Port`. Each operation asks for `Port` again (`outer <- Port`), which
resolves to the handler one level out, and forwards to it. Because the layer sits on `Port` and
not on `Publish[M]` or `Subscribe[M]`, one handler covers every entity of every message type. It
also sees CDR bytes, which a recorder can write as they are.

## How to add a layer

1. Add a case to `Layer`, with the fields its config holds.
2. Add its parse case to `parse_layer`: the key is the layer's name and the value holds its fields.
3. Write its handler of `Port`, or of `Port + Wait` if it suspends or watches wake-ups (a delay, a
   record of wake order). Each operation does its work and forwards to `outer <- Port` (or
   `outer <- Wait`). `stack` already lets `Wait` through, so its signature does not change.
4. Add its arm to `stack`. The match is exhaustive, so step 1 without this step does not compile.
5. Add what the handler requires (for example `State[Int]` for a seeded generator) to the `uses` of
   `stack`, `simulate` and `run`.

## What the types guarantee, and what the config chooses

- The config can only choose among handlers compiled into the program. An unknown name fails at
  startup with `UnknownExecutor`, `UnknownLayer` or `UnknownField` (a misspelled key, which would
  otherwise run a fault test with no faults). Every `Layer` the parser can return has a
  handler, because the match in `stack` is exhaustive.
- Node code is typed against `Port`, `Wait` and the entity effects only. The `uses` of `run` is the
  union of every layer's requirements, whether or not the config uses that layer.
- The config cannot express a wrong order, but it can express a surprising one. The next section
  shows how order changes meaning. No type rules out a combination. `parse` rejects the one that
  is wrong for sure: a `replay` that is not the only layer or not on the `test` executor fails with
  `MisplacedReplay`.

## The timing layer

`Timing.timed` opens `State[Timings]` and the `TimingLayer` handler, a handler of `Port + Measure`.

- **A run is a span between takes.** The handler sees `take`, `take_request` and `fire` on each
  entity. A run starts when one of them returns something and ends at the next one on the same
  entity, whatever it returns. When the queue is empty, that call is the one before the wait. In a
  burst, it is the next take, so a burst gives one run per message. Runs are kept by entity, so two
  tasks whose runs overlap do not mix.
- **Spans that code names use `Measure`.** `with Timing("name")` asks `Measure` for its path in
  `init` and records its duration in `release`. A `Timing` is itself a `Measure` handler, so a span
  nested in it gets the path `outer/inner`. `stack` always provides `Unmeasured`, so node code that
  uses `Timing` compiles under every config. The timing layer replaces it inside its part of the
  stack.
- **A named span is not attached to the run it is in.** The layer cannot tell which task called it.
  "The run in progress" is ambiguous once two handlers wait at the same time. So the path of a span
  comes only from the `Timing` scopes around it.
- **The clocks come from the base.** `Stopwatch` gives nanoseconds. `run` provides
  `SteadyStopwatch` (CLOCK_MONOTONIC in C, `process.hrtime` in JS) for `Rcl`. `simulate` provides
  `ClockStopwatch`, which reads virtual time, so a test that sleeps 5 ms in a handler sees exactly
  5 ms. `Clock` itself has millisecond resolution, which is too coarse for real handlers.
- **Publishing stays out of the node's way.** The publisher opens on the first node the program
  opens and closes with it. A publisher that cannot open, or a publish that fails, is dropped with
  a line on stderr (none after shutdown), because measuring must not make node code fail. Stats
  measured after the first node closes wait for the next node.
- **Publishing happens at the end of a run, not on a timer.** `Port` operations cannot suspend, and
  a timer task of its own would need a node and a `Task.Group` around the body. So a handler that
  hangs publishes nothing until it returns, a quiet topic publishes as often as it gets messages,
  and the stats of the last partial period are lost when the program shuts down before its nodes
  close.
- **`stack` needs a `Stopwatch`.** A caller of `stack` outside `run` and `simulate` provides one, as
  `test/layers_test.emel` does with `ClockStopwatch`.

## Order

`layers` lists layers from the outside in. A call from the node reaches the innermost layer first
and the base last, and its result comes back through the outermost layer first. `trace` writes a
line after the operation returns, so a line means the operation returned without failing at the layers outside the trace, and of two traces the
outer one writes first. `test/layers_test.emel` checks this with two traces from a config.

Against a layer that drops publishes:

| Stack, outer to inner | What the trace sees |
| --- | --- |
| trace, drop | what reached the wire |
| drop, trace | everything the node sent |

To replay a node's inputs, record inside the faults on the receive side. A record outside the
faults keeps the input from before the faults were applied.

## Alternatives

| Shape | Kept or not |
| --- | --- |
| One handler per layer, stacked by recursion over a closed enum (this design, shape A of the prototype) | Kept. Each layer has its own fields and requirements. |
| Layers on `Publish[M]` and `Subscribe[M]` (shape B) | Not kept. It needs a `with` per entity and per type, and a config cannot name a message type. |
| All layers nested in a fixed order, each switched on or off (shape C) | Not kept. The config cannot change the order, which is the point of #22. |
| One forwarding handler that matches on the layer inside each operation | Not kept. It saves the forwarding code, but every layer's state and requirements land in one handler, and each operation grows a match over all layers. |

A handler that wraps any effect is not possible in Emela 0.29: a user effect cannot take a set of
effects as a type parameter (E4009). So every layer forwards each `Port` operation by hand. When
`Port` gains an operation, each layer handler gains a forwarder.

## Limits the next layers will meet

- `Port` operations are `fn`, so they cannot suspend (E4303). A record layer cannot write a file
  from inside `publish`. It buffers in `State` and writes when the run ends, or it suspends on the
  `Wait` side.
- A delay belongs on `Wait`, the one suspension point. A delay layer handles `Port + Wait`.
  `stack` takes and provides both.
- A delay layer must never reorder messages (decided 2026-12-20). A delay holds back the messages
  of a topic as a queue, so a later message waits at least as long as an earlier one.
- In a layer handler with a type parameter, do not use a value of that type inside `loop`
  (emela-lang/emela#1150). The build fails on js and native.
- `run` links rcl because of the `Real` arm, even for a `test` config. Tests under `emela test`
  call `simulate`.

## Config format

The config is JSON, read with `Std.Json`. YAML 1.2 contains JSON, so a file written now stays valid
YAML. `emela-lang/x/yaml` v0.2.1 builds on js only: it calls `String.chars`, which the native target
does not support yet. The fix is emela-lang/x#48. When a release with the fix exists, YAML support
is a dependency in `Pome.toml` and a different parse call in `parse`. A vendored copy through
`[replace]` would work today, but it adds a second copy of the parser that becomes dead weight when
#48 merges.
