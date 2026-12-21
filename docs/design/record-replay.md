# Record and replay: two layers of `Rcl.Layers`

Issue #23. A concurrency bug in a node is hard to reproduce: it depends on which message or timer
woke which task, and in what order. Every delivery to a node goes through `Port`, and every
wake-up goes through `Wait`, so two layers can capture a run and play it back. The node code does
not change. Only the config does.

```json
{"executor": "events", "layers": [{"record": {"path": "run.rec"}}]}
{"executor": "test",   "layers": [{"replay": {"path": "run.rec"}}]}
```

`./run.sh run -- layered config/record.json fusion` records the fusion node on ROS 2.
`./run.sh run -- layered config/replay.json fusion` replays it on TestRos, with no ROS traffic.
The replay exits 0 and prints `[replay] N events matched run.rec`. When the node does something
else, it prints `[replay] diverged at line n: expected ..., got ...` and fails with
`ReplayDiverged(n:, expected:, actual:)`.

## What is recorded

`Rcl.Record` (`src/rcl/record.emel`) sorts the `Port` operations into four classes. Each class has
its own replay rule.

| Class | Operations | Recorded | On replay |
| --- | --- | --- | --- |
| Delivery | a take that returned data, `take_request`, `take_response`, `fire` that fired, `wait_server` returning | the CDR, request header, sequence number or timer times, and the receive time (`taken_at`) | fed to the node in recorded order |
| Output | `publish`, `send_response`, `send_request` | the CDR (and header, and the sequence number the request got), and whether the send failed | compared with the record, per entity, in order; a recorded failure fails again, with `Shutdown` or with `RclError` and its message |
| Answer | `matched`, `server_ready` | the value | the latest recorded value before the replay position |
| Lifecycle | `open`, `close`, nodes, `cancel_timer`, `reset_timer` | one `open` line per entity, which names it | forwarded to TestRos |

A take that returned nothing is not recorded, and neither is a `wait`. Real `Rcl` returns spurious
wake-ups and an empty take after a burst of 32 (rcl_shim.h, yield), and TestRos does neither.
Recording them would make every replay diverge on noise.

An entity is named by its node, kind, topic or service name, type, and its ordinal among identical
entities of that node (`Identity`). Slots and node ids differ between runs, and tasks under
`Task.all` may open their entities in another order, so the open order cannot name them. Only the
ordinal depends on the open order: two identical entities (same node, kind, name and type) opened
by racing tasks can swap.

## The replay rule

Replay keeps the recorded deliveries and outputs that have not happened yet. The earliest of them
is the replay position.

- A take, or a `wait`, gets its entity's next recorded delivery only when that delivery is at the
  replay position (everything recorded before it has happened again) and its recorded time has
  come on virtual time. Otherwise a take returns nothing and a `wait` sleeps on virtual time. This
  one gate reproduces the wake order of the tasks. `try_take` skips the time check: a poll gets
  its message as soon as the message is at the replay position, however early on virtual time.
- An output must equal the next recorded output of its entity. A different one, or one more than
  the record holds, is a divergence at once. A missing one holds the position, so the deliveries
  after it never come. After `STUCK_MS` (1000) virtual milliseconds past the recorded time of the
  position, replay reports a divergence at the missing output. Replay starts the node at time 0,
  while on ROS it opened its entities a few milliseconds into the record, so a node that polls
  requests, responses or timers without waiting, with a period longer than `STUCK_MS`, can be
  reported stuck for that reason.
- Deliveries come at their recorded time. The node's `Clock` on replay is the virtual time plus the
  recording's start (`start_ms` in the header), so `Clock.now()` and `taken_at` read what they read
  when the node was recorded. Replay runs TestClock in ticks of 1/1000 ms and the node's clock
  divides them back, so a task that polls for its turn while another goes first in the same
  millisecond does not move the millisecond the node reads. `test/record_test.emel` checks
  `Clock.now()` with a record that starts at 5000 ms and with two deliveries in one millisecond.
- Past the end of the record, a take returns nothing and a `wait` fails with `Shutdown`, as when the
  recorded run was stopped. A node that only polls with `try_take` and `Clock.sleep` never waits,
  so it runs on after the record ends; stop it with a timeout. A take also reports the stuck
  position, so such a node that drops an output still diverges. `each`, `every` and `serve` end normally on it. A send that failed with
  `Shutdown` in the recorded run marks where the run was shutting down, so a `wait` fails with
  `Shutdown` once it is the earliest event left and its recorded time has come. An output past
  the end is a divergence. When two tasks race to their final sends at shutdown, the one that
  loses may be reported as "the node ended".
- At a divergence, replay writes the line to stderr, and every later data operation fails with
  `Shutdown`, so the node ends. The layer then fails with `ReplayDiverged`, also when the
  `Shutdown` leaves the node's code. A node that turns that `Shutdown` into an error of its own
  hides the typed `ReplayDiverged`, and only the stderr line shows the divergence (the same Emela
  limit as below). When the node ends with recorded events left, that is a divergence at the first
  one left.
- A `wait` on an entity the node has closed, or whose node it has closed, fails with `Shutdown`, as
  in `Rcl` and TestRos. A close during the wait is seen when the waiter next wakes, at the latest
  at the recorded time of the next event.

Outputs are matched per entity, by content and order. An output may come earlier than recorded:
replay runs node code in no virtual time, and a real recording carries latency that replay does
not reproduce (a channel handoff, a late `Clock.sleep`). Two tasks that publish on different topics
between two deliveries may do so in either order. An output cannot come later than a delivery the
record places after it, because a pending output holds the replay position; a node that waits for
that delivery before sending is reported at the output after `STUCK_MS`.

## The file

JSON Lines: a header `{"rclemel_record":1,"start_ms":...}`, then one line per event:

```text
{"e":0,"n":0,"open":{"kind":"subscription","name":"range/left","node":"fusion","ordinal":0,"type":"std_msgs/msg/Int32"},"t":3}
{"e":0,"n":5,"t":131,"take":{"at":131,"cdr":"AAEAAPQBAAA="}}
{"e":3,"n":6,"publish":{"cdr":"AAEAACwBAAA="},"t":201}
```

`n` is the line number that a divergence names, `t` the milliseconds since the record started,
`e` the entity. CDR is base64, which `Std.Json` writes for `Dynamic.Binary`.

| Format | Kept or not |
| --- | --- |
| JSON Lines (this design) | Kept. `Std.FileSystem` reads and writes text only. A line is a complete event, so a run that crashes keeps every line written before; replay drops a last line that was cut short. `jq` and `grep` read it. |
| MCAP | Not kept. It is binary, and Emela 0.29.1 has no binary file API, so it needs a new C and JS host function. Its model is topics of timestamped messages. The record is one order over deliveries, outputs, answers and timer calls, which would sit in a custom channel anyway, and rclemel has no message definitions at run time for a `ros2msg` schema. An export of the message lines to MCAP can come later. |
| A binary framed format of our own | Not kept. The same host-function cost as MCAP, and no tool reads it. |

The record layer writes its buffer each time a task waits, the only point where a `Port` layer may
suspend, and the rest when `body` returns or fails with `Shutdown`. One task writes at a time, so
lines reach the file in order. A write that fails puts its lines back in the buffer, and lines a
write was carrying when its task was interrupted are written again at the end; replay drops the
repeat. `Std.FileSystem` finishes a write even when its task is interrupted, so the repeat is always
whole lines. No test interrupts a write. A task interrupted in a write also stops later waits from
writing, so the lines after it reach the file only when `body` returns. Replay refuses a record
whose line numbers have a gap. A node that never waits keeps its lines in memory until `body`
returns.

A node that fails with another error (a `CdrError`, say) loses the lines since its last wait. Emela
0.29.1 cannot catch an error of a type parameter and raise it again (an escape arm names a
constructor or `_`, and `_` takes no guard), so the layer can only catch `Shutdown`, which it knows.

## Alternatives for the replay rule

| Rule | Kept or not |
| --- | --- |
| Deliveries gated on the earliest pending event, outputs compared per entity (this design) | Kept. It reproduces the wake order and tolerates the noise that only the real executor makes. |
| A full transcript: every `Port` call, empty takes and wakes included, replayed one by one | Not kept. Spurious wake-ups and the burst yield of real `Rcl` are not in TestRos, and a fixed node that polls once more would diverge with identical outputs. |
| Outputs also checked against the deliveries before them, with a time window | Not kept. Four review rounds found that any window either misses an output moved across a delivery or flags a handoff whose real latency replay does not reproduce. |
| Deliveries fed through TestRos (publish the recorded messages into the simulated graph at their times) | Not kept. TestRos then decides which task wakes first, so the order is not the recorded one. |

## What can be made deterministic

| Source of difference | Deterministic on replay | Why |
| --- | --- | --- |
| Which delivery wakes which task, and in what order | Yes | The gate releases deliveries in recorded order. |
| Emela task switching at `Port` and `Wait` | Yes | `Port` is Immediate, so a task runs from one wait to the next without a switch. The order of the waits is the recorded order. |
| Task switching at other suspension points (`Clock.sleep`, `Channel`, `Semaphore`, `Task.Group` joins) | Partly | These are not recorded. Virtual time follows the recorded times, so a sleep in the node ends near where it did. Two tasks that race on a channel between two deliveries can run in another order. |
| Message contents, request headers, sequence numbers, timer times | Yes | Replayed byte for byte from the record. |
| `taken_at` | Yes, to the millisecond | The receive time is recorded with the take, relative to the record start. |
| `Clock.now()` in the node | To the millisecond when a delivery arrives on time; a waiter can read up to 2 ms after its turn comes, a consumer that takes the event ahead of it late delays it by as much, and `try_take` can get its message early | A delivery waits for its recorded time. Virtual time does not advance while a task runs, so a node that reads the time twice between deliveries reads the same value both times. |
| `TimerEvent` times | As recorded | They are replayed as rcl gave them, not shifted to virtual time. |
| Randomness | No | A random generator outside `Port` is not recorded. Seed it from the config or pass it as an effect to make it replayable. |
| `Ros.is_shutdown()`, `Ros.shutdown()`, `wait_for_shutdown` | No | `Ros` is not a `Port` operation, so these go to TestRos. |
| Errors from rcl (`RclError`) in the middle of a run | For sends only | A send that failed is recorded with its error and fails the same way on replay. A take or a wait that failed is not recorded. |
| `cancel_timer`, `reset_timer` | Not compared | Timer calls come from the record, so these have no effect on replay. |

## Limits

- The record must come from inside every fault layer on the receive side, as `layers.md` says, so
  that it holds what the node saw. `replay` must be the only layer and needs the `test` executor,
  or `parse` fails with `MisplacedReplay`. A layer between the node and the replay would change
  what the node sees or sends, and a layer outside it sees only opens and closes.
- `taken_at` has millisecond resolution and no source time. #57 adds `Port.taken_info` with both;
  when it lands, `Recorder` and `Replayer` need forwarders for `check_type` and `taken_info`, as
  `Tracer` does, and the take line can carry the source time.
- `Json.parse` reads by code point into a list, so a record of many thousands of lines loads
  slowly. That is fine for a debugging run of seconds to minutes.
- A send refused with `Shutdown` is taken as the run shutting down. rcl also answers `Shutdown` for
  a send on an entity that another task closed, which only the Ros layer does (`Ros.close`); such
  a record ends the replayed waits at that send.
- The Ros layer (`src/ros.emel`) is not covered by the tests here. Its `Ros.run` waits for
  `Ros.wait_for_shutdown()` after the body, and replay never shuts TestRos down, so a replayed Ros
  layer node does not exit by itself.
