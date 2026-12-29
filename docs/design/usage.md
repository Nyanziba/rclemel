# rclemela: ROS 2 as Emela effects

Candidate C ("effects-first"). Every snippet below is copied from the Pome in `rclemela/` and
passes `emela check` with emela 0.29.3; the tests at the end pass under `emela test` on both the js
and the native target without ROS installed.

```text
rclemela/
  src/rcl.emel             Rcl: effects, entity handlers, Rcl (real context), TestRos (simulated), Port and Wait
  src/rcl/interface.emel   Rcl.Interface: trait Message, TypeName, CdrError
  src/rcl/qos.emel         Rcl.Qos: Qos and the usual profiles
  src/rcl/qos_event.emel   Rcl.QosEvent: the QoS event statuses a watcher reports
  src/rcl/cdr.emel         Rcl.Cdr: CDR writer/reader for codecs (hand-written now, generated in phase 4)
  src/rcl/sim.emel         Rcl.Sim: the in-memory graph behind TestRos, as pure functions
  src/rcl/layers.emel      Rcl.Layers: the executor and Port layers, chosen from a config file
  src/rcl/names.emel       Rcl.Names: node, topic and service names resolved as rcl does, for TestRos
  src/rcl/timing.emel      Rcl.Timing: the timing layer and `with Timing("name")` spans
  src/rcl/params.emel      Rcl.Params: parameter values, typed reads, which sections name a node
  src/rcl/param_store.emel Rcl.ParamStore: declared parameters, rclcpp's set rules, the six services
  src/rcl_shim.h, .c       the C side: slot table, one wake protocol, wait thread, signal relay
  src/std_msgs.emel, src/example_interfaces.emel   hand-written messages in the generated shape
  src/examples/*.emel      the programs below
  test/*.emel              node logic under TestRos, codecs, routing rules
```

## The model in five lines

1. `Rcl(executor: Events)` is the ROS context, and because it is a handler it is also the executor.
   Swap it for `Rcl(executor: WaitSet)` or `TestRos`; node code does not change.
2. `Node(name:, namespace:)` provides the current node by name; entities opened inside belong to it
   and resolve their names in its namespace.
3. Entities are handlers with lifetimes: `Publisher[M]`, `Subscription[M]`, `Timer`,
   `Service[Q, A]`, `Client[Q, A]`. Leaving the `with` destroys them, in the order rcl needs.
4. There are no callbacks. A task waits on an entity (`take`, `tick`, `receive`, `call`); concurrency
   is `Task.Group` / `Task.all`; `Rcl.each`, `Rcl.every`, `Rcl.serve` are the callback-shaped loops.
5. Ctrl-C closes the context like a closed `Queue`: every wait fails with `Shutdown`, the loops end
   normally, the withs unwind, and `main` returns 0. Outside of the loops, take `Shutdown` in an
   `escape`: if it reaches `main`, the program ends with `error: Shutdown` and exit code 1.

## Talker

Publishes ten messages and ends. A `Publisher[M]` is typed: `publish` takes a `StringMsg`, and the
CDR codec is the `impl StringMsg: Message`.

```emela
import Rcl.{Events, Node, Publisher, Rcl}
import Rcl.Qos
import StdMsgs.{StringMsg}
import Std.Clock.{Clock}
import Std.Console.{Console}
import Std.Process.{Process}

pub fn main() {
  with Process(), Rcl(executor: Events), Node(name: "talker", namespace: "/") {
    console <- Console
    clock <- Clock
    with chatter = Publisher[StringMsg](topic: "chatter", qos: Qos.keep_last(10)) {
      List.each(List.range(1, 11), |n| {
        msg = StringMsg(data: "Hello World: #{n}")
        console.print_line("Publishing: '#{msg.data}'")
        chatter.publish(msg)
        clock.sleep(500)
      })
    }
  }
}
```

`Rcl` takes `--ros-args` from `Args` (so remapping, `__ns`, `__node` work as in every ROS program)
and needs `Process` (or `SystemArgs`) around it. `Node` needs `Rcl` (it requires the private port by
name); listing them in one `with` orders their inits by those requirements.

## Listener

The node logic is a function of the subscription's capability, so tests can call it.

```emela
import Rcl.{Events, Node, Rcl, Subscribe, Subscription}
import Rcl.Qos
import StdMsgs.{StringMsg}
import Std.Console.{Console}
import Std.Process.{Process}

## The node logic, against the effect: tests run it under `Rcl.simulate`.
pub fn listen(chatter: use Subscribe[StringMsg]) {
  console <- Console
  Rcl.each(chatter, |msg| console.print_line("I heard: [#{msg.data}]"))
}

pub fn main() {
  with Process(), Rcl(executor: Events), Node(name: "listener", namespace: "/") {
    with chatter = Subscription[StringMsg](topic: "chatter", qos: Qos.keep_last(10)) {
      listen(chatter)
    }
  }
}
```

`Rcl.each(sub, f)` is `loop { f(sub.take()) }` until `Shutdown`. `take` first takes what has already
arrived and suspends only when nothing has, so a busy topic costs one synchronous call per message,
not one task.

## A timer-driven node

demo_nodes_cpp's talker. The counter is `State`, owned by the loop.

```emela
import Rcl.{Events, Node, Publish, Publisher, Rcl, Tick, Timer}
import Rcl.Qos
import StdMsgs.{StringMsg}
import Std.Duration
import Std.Process.{Process}
import Std.State.{State}

## Publishes "Hello World: n" on each tick, n from 1.
pub fn tick_talk(chatter: use Publish[StringMsg], tick: use Tick) {
  State.run(1, || {
    Rcl.every(tick, |_| {
      st <- State[Int]
      n = st.get()
      chatter.publish(StringMsg(data: "Hello World: #{n}"))
      st.set(n + 1)
    })
  })
  ()
}

pub fn main() {
  with Process(), Rcl(executor: Events), Node(name: "ticker", namespace: "/") {
    with chatter = Publisher[StringMsg](topic: "chatter", qos: Qos.keep_last(10)), tick = Timer(period: Duration.milliseconds(500)) {
      tick_talk(chatter, tick)
    }
  }
}
```

`tick()` returns a `TimerEvent(expected_ns:, actual_ns:)` (rcl's call info). Periods missed while
nobody waited are skipped, as rcl does. `tick.cancel()` and `tick.reset()` are there too.

## Service server and client

```emela
import ExampleInterfaces.{AddTwoIntsRequest, AddTwoIntsResponse}
import Rcl.{Call, Client, Events, Node, Rcl, RclError, Serve, Service, Shutdown}
import Rcl.Interface.{CdrError}
import Rcl.Qos
import Std.Console.{Console}
import Std.Process.{Process}
import Std.Task.{Task}

## The server logic: answers every request until shutdown.
pub fn serve_adds(add: use Serve[AddTwoIntsRequest, AddTwoIntsResponse]) {
  Rcl.serve(add, |req| AddTwoIntsResponse(sum: req.a + req.b))
}

## The client logic: wait for the server and call it, giving up after a second. `Task.timeout`
## interrupts whichever wait is pending; an abandoned call's response is dropped in C.
pub fn ask(add: use Call[AddTwoIntsRequest, AddTwoIntsResponse], a: Int64, b: Int64) -> Option[Int64]
  fails Shutdown | CdrError | RclError {
  Task.timeout(1000, || {
    add.wait_for_service()
    add.call(AddTwoIntsRequest(a:, b:)).sum
  })
}

pub fn server_main() {
  with Process(), Rcl(executor: Events), Node(name: "add_two_ints_server", namespace: "/") {
    with add = Service[AddTwoIntsRequest, AddTwoIntsResponse](name: "add_two_ints", qos: Qos.services()) {
      serve_adds(add)
    }
  }
}

pub fn client_main() {
  with Process(), Rcl(executor: Events), Node(name: "add_two_ints_client", namespace: "/") {
    console <- Console
    with add = Client[AddTwoIntsRequest, AddTwoIntsResponse](name: "add_two_ints", qos: Qos.services()) {
      ask(add, 2, 3) match {
        Some(sum) -> console.print_line("Result of add_two_ints: #{sum}")
        None -> console.print_error_line("add_two_ints did not answer in time")
      }
    }
  }
}
```

Timeouts are not a parameter of `call`: they are `Task.timeout`, as for anything else that waits.
Without `Rcl.serve`, a server is `incoming = add.receive()` then `add.respond(incoming, response)`.
`Incoming[Q]` is a capability-bound type: it cannot outlive the service that received it, so a
request cannot be answered by the wrong service or after the service is gone.

## Guard condition

`GuardCondition` is rclcpp's guard condition: one task calls `trigger()`, another waits in `wait()`.
Triggers that come while nobody waits count as one, so a trigger before the wait is not lost. One
task waits on a guard at a time, as on any entity; a second waiter is a defect under `Rcl`. Like
every other operation, `trigger()` and `wait()` fail with `Shutdown` once the context shuts down, so
a loop on them ends with the node.

```emela
with guard = GuardCondition() {
  with tasks = Task.Group() {
    tasks.start(|| {
      guard.wait()
      console.print_line("woken")
    })
    guard.trigger()
  }
}
```

## Content-filtered subscription

`FilteredSubscription[M]` provides `Subscribe[M]`, as `Subscription[M]` does, with a content filter: the WHERE part of a DDS SQL
query over the message's fields, with `%0`, `%1`... parameters. The middleware evaluates it, so the
messages it rejects never reach the task.

```emela
with above = FilteredSubscription[Int32](topic: "numbers", qos: Qos.keep_last(10), filter: ContentFilter(expression: "data > %0", parameters: ["5"])) {
  Rcl.each(above, |m| console.print_line("#{m.data}"))   # only numbers above 5, under Fast DDS
}
```

`above.is_filtered()` says whether the middleware applies the filter. Fast DDS does. TestRos has no
SQL evaluator, so like an RMW without content filters it delivers every message and returns False:
node code that must hold on every middleware checks the condition itself as well. The filter is fixed
when the subscription opens; to change it, open a new one.

## Two subscriptions and a timer, concurrently

Each loop is a task; they share the latest readings through `State`, which is atomic between
suspension points (one thread, cooperative fibers).

```emela
import Rcl.{Events, Node, Publish, Publisher, Rcl, Subscribe, Subscription, Tick, Timer}
import Rcl.Qos
import StdMsgs.{Int32}
import Std.Duration
import Std.Process.{Process}
import Std.State.{State}
import Std.Task.{Task}

## The latest range from each side, in millimetres.
pub type Latest(left: Option[Int], right: Option[Int]) derive Eq, Show

## The nearer of the two readings, once both have arrived.
pub fn nearest(l: Latest) -> Option[Int] {
  (l.left, l.right) match {
    (Some(a), Some(b)) -> Some(Int.min(a, b))
    _ -> None
  }
}

pub fn fuse(
  left: use Subscribe[Int32],
  right: use Subscribe[Int32],
  tick: use Tick,
  out: use Publish[Int32],
) {
  State.run(Latest(left: None, right: None), || {
    Task.all([
      || Rcl.each(left, |m| {
        st <- State[Latest]
        st.update(|l| Latest(left: Some(m.data), ..l))
      }),
      || Rcl.each(right, |m| {
        st <- State[Latest]
        st.update(|l| Latest(right: Some(m.data), ..l))
      }),
      || Rcl.every(tick, |_| {
        st <- State[Latest]
        nearest(st.get()) match {
          Some(d) -> out.publish(Int32(data: d))
          None -> ()
        }
      }),
    ])
  })
  ()
}

pub fn main() {
  with Process(), Rcl(executor: Events), Node(name: "fusion", namespace: "/") {
    sensors = Qos.sensor_data()
    with left = Subscription[Int32](topic: "range/left", qos: sensors), right = Subscription[Int32](topic: "range/right", qos: sensors) {
      with tick = Timer(period: Duration.milliseconds(100)), out = Publisher[Int32](topic: "range/nearest", qos: Qos.keep_last(10)) {
        fuse(left, right, tick, out)
      }
    }
  }
}
```

ROS concepts map onto Emela's own tools rather than new API:

| rclcpp | rclemela |
|---|---|
| callback | a task looping on `take` / `tick` / `receive` (`Rcl.each`, `Rcl.every`, `Rcl.serve`) |
| executor | the handler of the context: `Rcl(executor: Events)`, `Rcl(executor: WaitSet)`, `TestRos` |
| `spin()` | `Task.all([...])`; it returns when the loops end at shutdown |
| ReentrantCallbackGroup | the default: tasks interleave only at waits |
| MutuallyExclusiveCallbackGroup | a shared `Semaphore(permits: 1)` around the callbacks' bodies |
| `rclcpp::shutdown()` | `ros <- Ros` then `ros.shutdown()` |
| `create_publisher<T>(topic, qos)` | `with p = Publisher[T](topic:, qos:) { ... }` |
| entity destruction | the end of its `with` |
| `create_guard_condition()`, `trigger()` | `with g = GuardCondition() { ... }`, `g.trigger()`, and `g.wait()` in the waiting task |
| `SubscriptionOptions::content_filter_options` | `with s = FilteredSubscription[T](topic:, qos:, filter: ContentFilter(expression:, parameters:))` |
| `is_cft_enabled()` | `s.is_filtered()` |
| `wait_for_message(msg, node, topic, timeout)` | `Task.timeout(ms, \|\| { with s = Subscription[T](topic:, qos:) { s.take() } })`; in `Ros`, `topic.once()` |
| message queue | none of ours: the QoS history is the only buffer (pull) |

## QoS and its events

Every `Qos` has all six policies set, deadline, lifespan and liveliness included, and the C side
passes them all to rmw: no rmw default is left. The profiles set `Unlimited`, `Unlimited` and
`Automatic(lease: Unlimited)`; change one with `Qos(deadline: AtMost(duration: d), ..q)`. A time of
0 is refused at open, because rmw reads 0 as its default.

A QoS event watcher is an entity of its own, opened on a publisher's or subscription's `id()`
inside its `with`, and read like a subscription (`src/examples/qos_watch.emel`):

```emela
fn subscribe(executor: Executor, topic: String, qos: Qos) {
  with Rcl(executor:), Node(name: "qos_watch", namespace: "/") {
    with sub = Subscription[StringMsg](topic:, qos:) {
      with late = SubscriptionWatch[DeadlineMissed](of: sub.id()), clash = SubscriptionWatch[IncompatibleQos](of: sub.id()) {
        with alive = SubscriptionWatch[LivelinessChanged](of: sub.id()), lost = SubscriptionWatch[MessageLost](of: sub.id()) {
          report_requested(sub, late, clash, alive, lost)
        }
      }
    }
  }
}

## Prints each message and each QoS event of a subscription until shutdown.
pub fn report_requested(
  sub: use Subscribe[StringMsg],
  late: use Watch[DeadlineMissed],
  clash: use Watch[IncompatibleQos],
  alive: use Watch[LivelinessChanged],
  lost: use Watch[MessageLost],
) {
  console <- Console
  Task.all([
    || Rcl.each(sub, |m| console.print_line("emela heard #{m.data}")),
    || Rcl.each_event(late, |e| console.print_line("emela requested deadline missed total #{e.total} change #{e.change}")),
    || Rcl.each_event(clash, |e| console.print_line("emela requested incompatible qos total #{e.total} policy #{e.policy}")),
    || Rcl.each_event(alive, |e| console.print_line("emela liveliness changed alive #{e.alive} not_alive #{e.not_alive}")),
    || Rcl.each_event(lost, |e| console.print_line("emela message lost total #{e.total} change #{e.change}")),
  ])
  ()
}
```

The status type picks the event: a subscription reports `DeadlineMissed`, `LivelinessChanged`,
`IncompatibleQos` and `MessageLost`, a publisher `DeadlineMissed`, `LivelinessLost` and
`IncompatibleQos` (`PublisherWatch[S](of: pub.id())`). A watcher of the wrong side does not
compile. There is one watcher per entity and kind, because rmw keeps one callback per kind and a
take resets the change counts. `Events` wakes a watcher from `rcl_event_set_callback`, `WaitSet`
from `rcl_wait_set_add_event`. Under `TestRos` the same events follow from the QoS values on
virtual time, as Fast DDS reports them; message loss, which an in-memory graph cannot cause, is
raised with the `Faults` effect.

## Switching executors

Change one `with` item. Nothing else in the program, and nothing in node code, mentions the executor.

```emela
with Process(), Rcl(executor: Events), Node(name: "ticker", namespace: "/") { ... }   # event-driven
with Process(), Rcl(executor: WaitSet), Node(name: "ticker", namespace: "/") { ... }  # the Emela-native executor
```

- `Events` (event-driven): rmw on-new-data callbacks wake the waiting task directly from the DDS
  thread (no thread of ours, lowest latency); a timer wakes through a timerfd armed at its next
  call time (nanosecond resolution).
  An entity whose RMW answers RCL_RET_UNSUPPORTED is served by the wait set, alone.
- `WaitSet` (Emela-native): one C thread runs `rcl_wait` over the entities that tasks are waiting
  on; timers are rcl timers. Works with every RMW.

Both run node code the same way: the Emela scheduler is the executor; only the source of wake-ups
differs. With both, a timer period is a whole number of milliseconds.

## Names and namespaces

`Node(name:, namespace:)` opens a node in a namespace. `"/"` and `""` are the root, and a relative
namespace such as `"robot"` is `/robot`. Topic and service names resolve as in rclcpp:

| name in the node `talker` in `/robot` | resolves to |
| --- | --- |
| `chatter` | `/robot/chatter` |
| `/chatter` | `/chatter` |
| `~/state` | `/robot/talker/state` |
| `{node}/x`, `{ns}/x` | `/robot/talker/x`, `/robot/x` |

Launch arguments rename, move and remap the node, as in rclcpp:

```sh
./run.sh run -- talker --ros-args -r __ns:=/robot -r __node:=t2 -r chatter:=talk   # /robot/t2 on /robot/talk
./run.sh run -- listener --ros-args -r listener:chatter:=talk                       # a rule for one node
```

- `node.name()` and `node.namespace()` of `NodeScope` give the name and namespace after remapping.
  `Rcl.resolve_topic_name(name)` and `Rcl.resolve_service_name(name)` give the fully qualified name.
- `Rcl` leaves resolution to rcl. TestRos resolves with `Rcl.Names`, and `Rcl.simulate_args(args, body)`
  gives it the program's arguments, so tests see the same names. `Sim.messages(world, topic)` takes the
  fully qualified name.
- `./run.sh run -- names_check` resolves the cases in `src/examples/name_cases.emel` with rcl and with
  `Rcl.Names`, and fails if either differs from the expected result. `verify.sh` runs it.
- A `rostopic://` or `rosservice://` rule (`-r rostopic://chatter:=talk`) applies only to topics or
  only to services. rcl still reads the deprecated bare `from:=to` outside `--ros-args`, and so does
  TestRos.

## Choosing the executor and layers from a config

`Rcl.Layers` (`src/rcl/layers.emel`) reads the executor and a stack of layers from a JSON file at
startup. The node code stays as it is. A layer is a handler of `Port` that forwards each operation
to the `Port` outside it, so it sees every publish, take, request and timer of every entity.

```json
{
  "executor": "events",
  "layers": [
    {"trace": {"tag": "outer"}},
    {"trace": {"tag": "inner"}}
  ]
}
```

- `executor` is `events`, `waitset` (`Rcl(executor:)`) or `test` (TestRos on virtual time).
- `layers` lists the layers from the outside in. The node's operations reach the last one first.
  It defaults to none, which is the production setting.
- `trace` forwards each operation, then writes it to stderr as `[tag] ...`. The tag defaults to
  `trace`.
- `timing` measures handler runs and spans, and publishes the stats (next section).
- An unknown executor, layer or key fails with `UnknownExecutor(name:)`, `UnknownLayer(name:)` or
  `UnknownField(name:, of:)` before the context opens. A layer that is not an object with one key
  fails with `DecodeError`.

`src/examples/layered.emel` runs the examples' node logic under a config:

```emela
config = Layers.parse(fs.read_text(path))
node match {
  "listener" -> Layers.run(config, || {
    with Node(name: "listener", namespace: "/") {
      with chatter = Subscription[StringMsg](topic: "chatter", qos: Qos.keep_last(10)) {
        Listener.listen(chatter)
      }
    }
  })
  ...
}
```

Open the node and its entities inside the body of `Layers.run`. `Node` and the entity handlers take
`Port` from where they are opened, so an entity opened outside `run` goes through no layer.

The order matters when a layer changes the traffic. With a layer that drops every second publish,
a trace outside it sees only what reaches the wire, and a trace inside it sees everything the node
sends (`test/layers_test.emel`):

```emela
Layers.simulate([Trace(tag: "wire")], || with DropEverySecond { send_and_hear() })   # 2 of 4 traced
Rcl.simulate(|| with DropEverySecond { Layers.stack([Trace(tag: "intent")], send_and_hear) })  # 4 of 4
```

A program that calls `Layers.run` links rcl even when its config says `test`, because the `events`
and `waitset` arms open `Rcl`. Under `emela test` (js, or native without ROS), call
`Layers.simulate(layers, body)` instead. It is the `test` arm of `run` and also returns the world.

### Measuring handler runs

The `timing` layer (`Rcl.Timing`, `src/rcl/timing.emel`) measures how long each handler run takes,
with no change to node code:

```json
{"executor": "events", "layers": [{"timing": {"topic": "/rclemel/timing", "period_ms": 1000}}]}
```

- A run starts when a take or a timer call returns something and ends at the next take or call on
  the same entity. So `each`, `every` and `serve` are measured one run at a time, also in a burst.
  A run includes the decode and any wait inside the handler. A `try_take` that returns a message
  also starts a run, which ends at the next take on that subscription.
- A run is named `node/topic`, `node/service` or `node/timer_<ms>ms`.
- Code names finer spans with `with Timing("name") { ... }`. Nested spans give `parse/fit`. Under a
  config with no timing layer, a span measures nothing.
- When a run ends `period_ms` (default 1000) or more after the last publish, the layer publishes
  what it measured since then on `topic` (default `/rclemel/timing`) as a
  `diagnostic_msgs/msg/DiagnosticArray`: one status per
  path, sorted, with `count`, `mean_ns`, `max_ns` and `last_ns`. ROS messages cannot nest, so the
  tree is in the `/` of the names. rqt_robot_monitor shows that as a tree, and Foxglove's Raw
  Messages panel shows each status with its values.

```emela
Rcl.each(chatter, |msg| {
  with Timing("parse") {
    ...
    with Timing("fit") { ... }
  }
})
```

```bash
ros2 topic echo /rclemel/timing diagnostic_msgs/msg/DiagnosticArray
```

## Parameters

A node declares its parameters, reads and sets them, and serves them to `ros2 param`. The value
given at launch (`--ros-args -p name:=value`, `--params-file file.yaml`) wins over the default.
The default, or the expected type, sets the type that a read returns.

```emela
import Rcl.{Events, Node, Rcl}
import Std.Console.{Console}
import Std.Process.{Process}

pub fn main() {
  with Process(), Rcl(executor: Events), Node(name: "driver", namespace: "/") {
    Rcl.with_parameters(|| {
      console <- Console
      speed = Rcl.param("speed", default: 0.3)          # Float
      waypoints = Rcl.param("waypoints", default: [0])  # List[Int]
      robot: String = Rcl.required_param("robot")       # fails with MissingParam if not given
      console.print_line("#{robot}: #{speed} #{waypoints}")
    })
  }
}
```

`Rcl.with_parameters(body)` provides the `Parameters` effect. Until `body` returns, it serves the
six parameter services (`/driver/get_parameters`, `set_parameters`, `set_parameters_atomically`,
`list_parameters`, `describe_parameters`, `get_parameter_types`) in tasks of its own, and it
publishes each declaration and each change on `/parameter_events`. `Ros.run` opens it for its node,
so in the Ros layer the same calls are `Ros.param`, `Ros.declare`, `Ros.required_param`,
`Ros.set_param` and `Ros.on_set_params`. See `src/examples/param_echo.emel`, which reads its
parameters and ends, and `src/examples/param_tune.emel`, which declares parameters with
descriptors and a check, and prints them each time `ros2 param set` changes them:

```sh
./run.sh run -- param_echo --ros-args -p robot:=r1 -p speed:=0.5 -p waypoints:="[1, 2, 3]"
./run.sh run -- param_echo --ros-args --params-file params.yaml
./run.sh run -- param_tune --ros-args -p robot:=r1   # then: ros2 param set /emela_tune speed 0.8
```

- The first read declares the parameter. Later reads return its current value, which
  `Rcl.set_param` and `ros2 param set` change, so a timer that reads `Rcl.param("speed", default:
  0.3)` on each tick sees a new speed at once.
- `Rcl.declare(name, default:, descriptor:)` declares with an rcl_interfaces `ParameterDescriptor`:
  a description, `read_only`, an integer or floating point range, `dynamic_typing`. Write it as
  `ParameterDescriptor(read_only: True, ..RclInterfaces.default_parameter_descriptor())`. Declaring
  a declared parameter with another descriptor fails with `ParamRejected`.
- An Int (or List[Int]) parameter without an integer range gets Int's 32-bit range, and one declared
  with a range beyond 32 bits is refused, so `ros2 param set` cannot give it a value that the next
  Int read would refuse. Read a wider integer as Int64.
- A set is checked as rclcpp checks it: the parameter is declared, it is not read-only, the value
  has the declared type (unless `dynamic_typing`), and it is in the range. Then each check added by
  `Rcl.on_set_params` sees the values, with the current values of every parameter, and may
  `Reject(reason:)` them. A check is pure, so a set never waits. A refused set fails with
  `ParamRejected(reason:)`, and `ros2 param set` prints the same reason as for an rclcpp node.
  `set_parameters_atomically` sets all of the values or none.
- A parameter can be read as Bool, Int, Int64, Float, String, or a List of any of them. ROS
  integers are 64-bit. An Int read fails on a value outside Int's 32 bits, so read those as Int64.
- Types are strict, as in rclcpp. `-p speed:=1` is an integer, so a Float read fails with
  `ParamTypeMismatch(name:, expected: "double", actual: IntegerParam(1))`. Write `1.0`.
  `ros2 param set /driver speed 1` is refused for the same reason.
- A node gets the values of each YAML section that names it: `/**`, a `*` segment, or its fully
  qualified name after `__ns` and `__node` remapping. A later section overrides an earlier one. A
  `-p` value goes into the `/**` section, so a section for the node's own name in a params file
  overrides it, as in rclcpp.
- Tests give values with `Rcl.simulate_with(sections, body)`, where each section is
  `Section(node: "/**", values: [("speed", DoubleParam(0.5))])`. They can also use
  `Ros.simulate_with(name, [("speed", DoubleParam(0.5))], body)`. A simulated node matches
  sections on its fully qualified name, as under `Rcl`: `/name` in the root namespace, and a test
  calls its services as `/name/set_parameters` with an ordinary `Client`.
  `Rcl.Sim.messages(world, "/parameter_events")` reads the events.
- Not done: byte array parameters, undeclaring a parameter (`ros2 param delete`), parameters that
  are set without being declared, and `use_sim_time`.

## Testing node logic without ROS

`Rcl.simulate(body)` opens `TestRos` (an in-memory graph), `TestClock` (virtual time from 0) and the
world's `State`, and returns the body's value with the final world. Node code inside is the code
that `main` runs. Inputs are published by the test itself on the same topics; outputs are read from
the world (`Sim.messages`) or by subscribing.

```emela
import Examples.AddTwoInts
import Examples.Fusion
import Examples.Listener
import Examples.Ticker
import ExampleInterfaces.{AddTwoIntsRequest, AddTwoIntsResponse}
import Rcl.{Client, Node, Publisher, Ros, Service, Subscription, Timer}
import Rcl.Qos
import Rcl.Sim
import StdMsgs.{Int32, StringMsg}
import Std.Clock.{Clock}
import Std.Console.{TestConsole}
import Std.Duration
import Std.State.{State}
import Std.Task.{Task}

@test
fn ticker_publishes_once_per_period() {
  (_, world) = Rcl.simulate(|| {
    ros <- Ros
    clock <- Clock
    with Node(name: "ticker", namespace: "/") {
      with chatter = Publisher[StringMsg](topic: "chatter", qos: Qos.keep_last(10)), tick = Timer(period: Duration.milliseconds(500)) {
        with tasks = Task.Group() {
          tasks.start(|| Ticker.tick_talk(chatter, tick))
          clock.sleep(1600)
          ros.shutdown()
        }
      }
    }
  })
  sent: List[StringMsg] = Sim.messages(world, "/chatter")
  assert sent == [StringMsg(data: "Hello World: 1"), StringMsg(data: "Hello World: 2"), StringMsg(data: "Hello World: 3")]
}

@test
fn listener_prints_what_it_hears() {
  (_, lines) = State.run([], || {
    Rcl.simulate(|| {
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

@test
fn add_two_ints_answers_a_client() {
  (sum, _) = Rcl.simulate(|| {
    with Node(name: "server", namespace: "/") {
      with add = Service[AddTwoIntsRequest, AddTwoIntsResponse](name: "add_two_ints", qos: Qos.services()) {
        with tasks = Task.Group() {
          tasks.start(|| AddTwoInts.serve_adds(add))
          with Node(name: "client", namespace: "/") {
            with client = Client[AddTwoIntsRequest, AddTwoIntsResponse](name: "add_two_ints", qos: Qos.services()) {
              AddTwoInts.ask(client, 2, 3)
            }
          }
        }
      }
    }
  })
  assert sum == Some(5)
}
```

`test/nodes_test.emel` also has the fusion node fed on virtual time (expects `[300, 200]` from
readings at 0, 150 and 250 ms with a 100 ms timer) and a client timing out against no server. The
simulated graph runs two nodes in one test (server and client above), so multi-node behaviour is
tested the same way.

How the simulation behaves: publications go to every subscription with the same topic and type,
keeping the newest `depth` (KEEP_LAST drops the oldest); requests go to the server with the same
name and responses back by sequence number; a request sent before any server exists is lost, as in
DDS; timers are due on virtual time and skip missed periods; delivery takes at most 1 virtual ms
(`Sim.POLL_MS`). After `ros.shutdown()` every wait fails with `Shutdown`.

## Running

```sh
./run.sh build                    # native build with rcl (paths as ~/rclemela/run.sh)
./run.sh run -- listener          # talker | listener | ticker | add_server | add_client | fusion | param_echo | param_tune | names_check
./run.sh run -- layered config/trace.json listener   # the node under a config (Rcl.Layers)
./layers.sh                       # each executor and the config errors on the rcl-linked binary
emela test                        # native, needs neither ROS headers nor libraries
emela test --target js            # same tests on Node.js
```
