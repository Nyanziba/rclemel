# Ros: bring a topic and use it

`Ros` (`src/ros.emel`) is a convenience layer on the effects of [usage.md](usage.md). A topic is a
value. Inside `Ros.run` you call methods on it, and the node opens what those calls need, on first
use. Callbacks run as Emela tasks of the run. The effects, handlers and TestRos of `Rcl` stay the
foundation: `Ros` is plain Emela on top of them. In `Rcl` the port becomes two public effects,
and the C shim gets two small reads and two rules about closed entities.

## Usage

```emela
import Examples.Turtle
import GeometryMsgs.{Twist}
import Ros
import Ros.{Topic}
import Rcl.Qos
import TurtlesimMsgs.{Pose}
import Std.Console.{Console}
import Std.Duration
import Std.Process.{Process}
import Std.Task.{Task}

const POSE: Topic[Pose] = Ros.topic("/turtle1/pose")   # a topic as a const, Qos.keep_last(10)

pub fn main() {
  with Process() {
    Ros.run("emela_turtle", || {
      console <- Console
      qos = Qos.keep_last(10)                               # QoS is a value: bind it, change it
      pose: Topic[Pose] = Topic("/turtle1/pose", qos:)      # equal to POSE, so it shares its entities
      cmd: Topic[Twist] = Ros.topic("/turtle1/cmd_vel")
      sub = pose.on(|p| console.print_line("x #{p.x}"))    # a callback; returns a handle
      POSE.on(on_pose)                                      # a named fn works too
      Ros.every(Duration.milliseconds(100), || cmd.publish(Turtle.steer(pose.latest())))
      pose.on_lost(|| console.print_line("turtlesim is gone"))
      pose.on_found(|| console.print_line("turtlesim is back"))
      n = pose.publishers()       # matched publishers (rcl_subscription_get_publisher_count)
      m = cmd.subscribers()       # matched subscriptions (rcl_publisher_get_subscription_count)
      ago = pose.last_received()  # Option[Duration]: None until a message has arrived
      next = Task.timeout(1000, || pose.once())   # Option[Pose]: the next message, within 1 s
      console.print_line("#{n} publishers, #{m} subscribers, last message #{ago}")
      sub.cancel()                # removes this callback only
      Topic(qos: Qos.sensor_data(), ..pose).close()   # another QoS is another reader and writer
      ()
    })
  }
}

fn on_pose(p: Pose) {
  console <- Console
  console.print_line("theta #{p.theta}")
}
```

The body registers callbacks and returns. `Ros.run` then keeps going until shutdown: SIGINT,
SIGTERM or `Ros.shutdown()`. On shutdown every callback stops, the node closes what it opened, and
`Ros.run` returns normally, so `main` exits 0.

Tests run the same node code on TestRos, the in-memory graph on virtual time. The body calls the
node, plays turtlesim as a second node, and ends the run (from `test/turtle_ros_test.emel`):

```emela
@test
fn it_steers_from_the_newest_pose_and_notices_turtlesim_come_and_go() {
  (world, lines) = State.run([], || {
    with TestConsole {
      Ros.simulate("emela_turtle", || {
        clock <- Clock
        TurtleRos.node()
        with Node(name: "turtlesim", namespace: "/"), turtlesim = Publisher[Pose](topic: POSE.name, qos: POSE.qos) {
          clock.sleep(150)
          turtlesim.publish(pose(5.0, 5.0, 0.0))
          clock.sleep(100)
          turtlesim.publish(pose(10.0, 5.5, 0.0))
          clock.sleep(100)
        }
        clock.sleep(200)
        Ros.shutdown()
      })
    }
  })
  sent: List[Twist] = Sim.messages(world, "/turtle1/cmd_vel")
  assert List.map(sent, |t| t.angular.z == 0.0) == [True, True, False, False, False]
  assert lines == ["turtlesim is there", "turtlesim is gone"]
}
```

`Ros.run_on(WaitSet, name, body)` runs the same body on the WaitSet executor.

## Types

```emela
## A topic: its name, its QoS and the type of its messages. Two equal topics share the node's entities.
pub type Topic[M](name: String, qos: Qos) derive Eq, Show
pub fn topic[M](name: String) -> Topic[M]                     # Qos.keep_last(10)

## A registered callback.
pub opaque type Callback(id: Int)

pub fn run[E, R](name: String, body: fn() -> () fails E uses { Body..., R })
  -> () fails E | RclError uses { Args, Clock, Async, ProcessHost, R }
pub fn run_on[E, R](executor: Executor, name: String, body: ...) -> ...   # same, another executor
pub fn simulate[E, R](name: String, body: ...) -> World fails E | RclError uses { Async, R }
pub fn shutdown() -> () uses { Rcl.Ros }

# Methods: `x.f(a)` is `Ros.f(x, a)` because `Topic` and `Callback` are types of this module.
pub fn publish[M: Message](topic: Topic[M], message: M) -> () fails Shutdown | RclError
pub fn latest[M: Message](topic: Topic[M]) -> M fails Shutdown | CdrError | RclError
pub fn once[M: Message](topic: Topic[M]) -> M fails Shutdown | CdrError | RclError
pub fn last_received[M: Message](topic: Topic[M]) -> Option[Duration] fails Shutdown | RclError
pub fn publishers[M: Message](topic: Topic[M]) -> Int fails Shutdown | RclError
pub fn subscribers[M: Message](topic: Topic[M]) -> Int fails Shutdown | RclError
pub fn on[M: Message](topic: Topic[M], f: fn(M) -> ()) -> Callback fails Shutdown | RclError
pub fn on_lost[M: Message](topic: Topic[M], f: fn() -> ()) -> Callback
pub fn on_found[M: Message](topic: Topic[M], f: fn() -> ()) -> Callback
pub fn on_deadline_missed[M: Message](topic: Topic[M], f: fn(DeadlineMissed) -> ()) -> Callback fails Shutdown | RclError
pub fn on_liveliness_changed[M: Message](topic: Topic[M], f: fn(LivelinessChanged) -> ()) -> Callback fails Shutdown | RclError
pub fn on_incompatible_qos[M: Message](topic: Topic[M], f: fn(IncompatibleQos) -> ()) -> Callback fails Shutdown | RclError
pub fn on_message_lost[M: Message](topic: Topic[M], f: fn(MessageLost) -> ()) -> Callback fails Shutdown | RclError
pub fn on_offered_deadline_missed[M: Message](topic: Topic[M], f: fn(DeadlineMissed) -> ()) -> Callback fails Shutdown | RclError
pub fn on_liveliness_lost[M: Message](topic: Topic[M], f: fn(LivelinessLost) -> ()) -> Callback fails Shutdown | RclError
pub fn on_offered_incompatible_qos[M: Message](topic: Topic[M], f: fn(IncompatibleQos) -> ()) -> Callback fails Shutdown | RclError
pub fn assert_liveliness[M: Message](topic: Topic[M]) -> () fails Shutdown | RclError
pub fn close[M: Message](topic: Topic[M]) -> ()
pub fn every(period: Duration, f: fn() -> ()) -> Callback fails Shutdown | RclError
pub fn cancel(callback: Callback) -> ()

# Parameters (Rcl.Parameters, from Rcl.with_parameters, which serve opens).
pub fn param[T: ParamType](name: String, default: T) -> T fails ParamTypeMismatch | ParamRejected
pub fn declare[T: ParamType](name: String, default: T, descriptor: ParameterDescriptor) -> T fails ...
pub fn required_param[T: ParamType](name: String) -> T fails MissingParam | ParamTypeMismatch | ParamRejected
pub fn set_param[T: ParamType](name: String, value: T) -> () fails ParamRejected
pub fn on_set_params(check: fn(List[(String, ParamValue)], Map[String, ParamValue]) -> Verdict) -> ()
```

`Body...` is what `Ros.run` provides to its body, written out so that its `with` can remove it:
`Port`, `Wait`, `NodeScope` and `Rcl.Ros` (from `Rcl` and `Node`), `Rcl.Parameters` (from
`Rcl.with_parameters`), `State[Graph]` (the node's
entities), `TaskGroup[E, {...}]` (the run's task group, by name) and `Clock` (from the caller). The callbacks'
own effects, such as `Console`, are the `R` that the caller provides around `Ros.run`.

The node's entities are one value in `State[Graph]`:

```emela
type Graph(next_id: Int, topics: Map[String, Opened], callbacks: Map[Int, Registered])
type Opened(reader: Option[Reader], writer: Option[Slot])     # per topic key
type Reader(slot: Slot, newest: Option[Received])           # newest message ever taken
type Received(cdr: Bytes, at: Instant)                     # at: when it arrived
enum Registered {
  Messages(key: String, slot: Slot)   # on: its own subscription
  Ticks(slot: Slot)                   # every: its timer
  Peers(key: String)                  # on_lost, on_found: poll the publisher count
  QosEvents(key: String, slot: Slot)  # on_deadline_missed, ...: its watcher on the reader or writer
}
```

The topic key is the name, the message type and the QoS. Two `Topic` values that are equal share
one reader and one writer. The same name with another QoS is another reader and writer.

## How it maps onto Rcl

`Ros.run(name, body)` is `with Rcl(executor: Events) { serve(name, body) }`, and `Ros.simulate` is
`Rcl.simulate(|| serve(name, body))`. `serve` is the same code in both:

```emela
with Node(name:, namespace: "/") {
  Rcl.with_parameters(|| {
    State.run(empty(), || {
      ros <- Rcl.Ros
      with Task.Group() {
        {
          body()
          ros.wait_for_shutdown()
        } escape {
          Shutdown -> ()
        }
      }
    })
    ()
  })
}
```

When the run ends, normally, by a callback's error or by an interruption from outside, the task
group stops first, then the parameter services, then the node's release closes every entity still
open in it, then the node.

So the executor is still the context handler, and the test double is still TestRos. Nothing in
`Ros` knows which one runs.

### Who owns the entities

The run owns them, not a `with`. Lazy open cannot use the entity handlers (`Subscription[M]` and
the others), because a handler lives exactly as long as its `with`, and a capability cannot leave
it (E4405). `Ros` therefore opens entities by value through the context's port, which this change
makes public as the interface for layers built on `Rcl`. `Slot` stays opaque. Each slot goes into
`State[Graph]` the moment it opens. It closes at `cancel`, at `close`, or with the node, whichever
comes first. `rclem_node_close` (and `Sim.remove_node` in TestRos) closes the entities still open in
the node before `rcl_node_fini`, because rcl needs them finalized first.

The port is now two effects. `Port` is the data plane (open, close, take, publish, matched, ...),
and none of its operations suspends. `Wait` holds the two operations that do (`wait`,
`wait_server`). This matters for the registry. Emela may switch tasks at any call whose effects are
not Immediate, and with `wait` inside `Port`, every helper that used the port was such a call. A
`close` in one task could then interleave with a lazy open in another and write back a stale
`State[Graph]`, losing an entity or reusing a closed slot. Now the functions that read and write
the registry use only Immediate effects (`Port`, `NodeScope`, `State`), so each runs as one step.
Two tasks that use a topic for the first time at once still open one entity.

### Callbacks are tasks

`on`, `every`, `on_lost` and `on_found` start a task in the run's group. The unnamed
`with Task.Group()` provides `TaskGroup` by name. Each `on` opens its own subscription: DDS hands every callback each
message its QoS keeps, and no fan-out queue exists in Emela. The task loops `take`, then `f(msg)`,
then `wait` when nothing is there, as `Rcl.each` does. No callback crosses into C (E5201): C only
completes the waiting task, as before.

A callback's errors are the group's errors. `Shutdown` inside a callback, such as a publish after
Ctrl-C, ends that callback. Any other error stops the other tasks, and `Ros.run` fails with it after
the node has closed its entities.

### How latest() waits

Each topic has one reader, opened on the first `latest`, `last_received` or `publishers`. These
calls drain it: they take everything that has arrived, without waiting, and store the newest
message with its arrival time. The drain uses only Immediate effects. `latest` and `last_received`
read `Clock` before it and pass the time in, so no `close` comes between finding the reader and
taking from it. `latest` returns the stored message. Before the first one, it looks
again every 5 ms (of `Clock`), and it fails with `Shutdown` if the context shuts down meanwhile. No
task ever waits on the reader, so any number of tasks can call `latest` at once without breaking
the shim's rule of one waiting task per entity.

The arrival time is the middleware's, not the time of the drain: a new port operation,
`taken_at(slot)`, returns rmw's `received_timestamp` of the last message taken (`rclem_slot_taken_at`
in C; TestRos returns the virtual time of the publication). So `last_received` stays exact however
rarely someone asks.

A first version drained the reader from a task of its own (a pump). It did not type-check once
`latest` was called from inside a callback: a task that starts a task of the same group through a
helper function is E4301 in emela 0.29.1, although spec 11.2 allows a task to start siblings. The
same limit means a callback cannot register another callback yet. Register callbacks from the body,
or from a function the body calls. A minimal reproduction:

```emela
fn start_one() {
  tasks <- TaskGroup
  tasks.start(|| ())
  ()
}

fn start_calling(f: fn() -> ()) {
  tasks <- TaskGroup
  tasks.start(|| f())
  ()
}

fn main() {
  with Task.Group() { start_calling(|| start_one()) }   # E4301: TaskGroup[{}, {}] is not provided
}
```

### once() is wait_for_message

`once` is rclcpp's `wait_for_message`. It opens a `Subscription[M]` of its own in a `with`, takes one
message and leaves the `with`, which closes the subscription however the wait ends: a message,
`Shutdown`, or `Task.timeout` interrupting it. It starts no task and needs no entry in
`State[Graph]`, so it also works inside a callback. Its timeout is `Task.timeout`, as for `call`.

It returns the first message that its new subscription receives, never the one that `latest` has
stored. On a real graph the subscription must first be discovered, so messages published in that
moment are missed, as with rclcpp. Under transient_local QoS it returns the oldest message a
publisher keeps. For a stream of messages, use `on`: `once` in a loop misses the messages between
calls.

### Liveness of peers

`publishers` and `subscribers` call a new port operation, `matched(slot)`. In C it is
`rclem_slot_matched`, which calls `rcl_subscription_get_publisher_count` or
`rcl_publisher_get_subscription_count`. It and `rclem_slot_taken_at` run on the runtime thread,
take no lock and never block, so the wake protocol and the 16 constraints of
[grounding.md](grounding.md) do not change.
TestRos counts the publishers or subscriptions with the same topic and type in the simulated graph.
The count includes the node's own publisher or subscription on that topic.

`on_lost` and `on_found` poll `publishers` every 100 ms and call `f` on each drop to 0 or rise from
0, the first discovery included. The count drops when the peer leaves the graph: at once when the
peer shuts down cleanly, after the DDS lease duration when it is killed. On a real graph, discovery
takes a moment, so a `publishers()` right after the run starts usually returns 0.

### QoS events

Each QoS event `on_*` opens one watcher (`Rcl.EventSpec`) on the topic's reader, for the reader-side
kinds, or on its writer, for `on_offered_*` and `on_liveliness_lost`. Both are opened on first use,
as `latest` and `publish` open them. Its task loops `take_event` and `wait`, as `on` loops `take`.
A second callback of the same kind on the topic fails with `RclError`, because rmw keeps one
callback per entity and kind. `cancel` closes the watcher only; `close` closes the topic's watchers
before its reader and writer, and C closes them first anyway.

`Ros.simulate`'s body may also use `Faults`, which `TestRos` provides, to cause message loss.

### Cancel and close

`cancel` forgets the callback, then closes its subscription or timer. The callback's task checks the
registry right before each take, with no task switch in between, so it never takes from a closed
slot. Its wait can still come after the close (Emela may switch tasks just before the call to
`wait`), so a wait on a closed slot fails with `Shutdown`, like a close during the wait. In C that
is new: a park on a stale handle now completes with SHUTDOWN instead of an error. TestRos does the
same, and a TestRos operation on a closed entity is a stale-handle `RclError`, as in C, so tests
catch a layer that touches a closed slot. A call of `f` that is already running, or whose message
was already taken, finishes after `cancel` returns.

`close` does the same for every callback of the topic, and closes the topic's reader and writer.
The stored newest message goes with the reader. The next use of the topic opens new entities.

## Where this differs from the agreed shape, and why

- `Ros.topic[Pose]("...")` is not valid Emela: a call takes no type arguments. The type comes from
  an annotation (`pose: Topic[Pose] = Ros.topic("...")`), or from use.
- Emela has no default arguments. `Ros.topic(name)` gives `Qos.keep_last(10)`. The constructor
  `Topic(name, qos: q)` takes any QoS, and `Topic(qos: q, ..t)` changes it.
- `const POSE = Topic[Pose](...)` becomes `const POSE: Topic[Pose] = Ros.topic(...)`. Without the
  annotation the const is generic over the message type.
- `Ros.run` needs `Process` (or `Args` and `Clock`) around it. The callbacks' own effects, such as
  `Console`, come from there too, so `Ros.run` cannot open `Process` itself.
- The handle that `on` and `every` return is a `Callback`.
- `on_found` is the "comes back" half of `on_lost`.
