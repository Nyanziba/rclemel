# rclemela: ROS 2 as Emela effects

Candidate C ("effects-first"). Every snippet below is copied from the Pome in `rclemela/` and
passes `emela check` with emela 0.29.1; the tests at the end pass under `emela test` on both the js
and the native target without ROS installed.

```text
rclemela/
  src/rcl.emel             Rcl: effects, entity handlers, Rcl (real context), TestRos (simulated), Port and Wait
  src/rcl/interface.emel   Rcl.Interface: trait Message, TypeName, CdrError
  src/rcl/qos.emel         Rcl.Qos: Qos and the usual profiles
  src/rcl/cdr.emel         Rcl.Cdr: CDR writer/reader for codecs (hand-written now, generated in phase 4)
  src/rcl/sim.emel         Rcl.Sim: the in-memory graph behind TestRos, as pure functions
  src/rcl_shim.h, .c       the C side: slot table, one wake protocol, wait thread, signal relay
  src/std_msgs.emel, src/example_interfaces.emel   hand-written messages in the generated shape
  src/examples/*.emel      the programs below
  test/*.emel              node logic under TestRos, codecs, routing rules
```

## The model in five lines

1. `Rcl(executor: Events)` is the ROS context, and because it is a handler it is also the executor.
   Swap it for `Rcl(executor: WaitSet)` or `TestRos`; node code does not change.
2. `Node(name:)` provides the current node by name; entities opened inside belong to it.
3. Entities are handlers with lifetimes: `Publisher[M]`, `Subscription[M]`, `Timer`,
   `Service[Q, A]`, `Client[Q, A]`. Leaving the `with` destroys them, in the order rcl needs.
4. There are no callbacks. A task waits on an entity (`take`, `tick`, `receive`, `call`); concurrency
   is `Task.Group` / `Task.all`; `Rcl.each`, `Rcl.every`, `Rcl.serve` are the callback-shaped loops.
5. Ctrl-C closes the context like a closed `Queue`: every wait fails with `Shutdown`, the loops end
   normally, the withs unwind, and `main` returns 0.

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
  with Process, Rcl(executor: Events), Node(name: "talker") {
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
  with Process, Rcl(executor: Events), Node(name: "listener") {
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
  with Process, Rcl(executor: Events), Node(name: "ticker") {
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
  with Process, Rcl(executor: Events), Node(name: "add_two_ints_server") {
    with add = Service[AddTwoIntsRequest, AddTwoIntsResponse](name: "add_two_ints", qos: Qos.services()) {
      serve_adds(add)
    }
  }
}

pub fn client_main() {
  with Process, Rcl(executor: Events), Node(name: "add_two_ints_client") {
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
  with Process, Rcl(executor: Events), Node(name: "fusion") {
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
| message queue | none of ours: the QoS history is the only buffer (pull) |

## Raw CDR: types named at run time

A relay, a recorder or a node wired from a config file may not know its message types when it is
compiled. `RawPublisher` and `RawSubscription` take the type name as a string and move the CDR as it
is (encapsulation header included), so the message needs no Emela binding. They provide the same
effects as the typed entities: `Publish[Bytes]` and `Subscribe[RawMessage]`, so `Rcl.each` works on
them. A `RawMessage` is the CDR plus a `MessageInfo`: when the message was published (`source_ns`)
and when it arrived (`received_ns`), in nanoseconds since the Unix epoch, or None when rmw did not
say. From `src/examples/raw_relay.emel`:

```emela
## Forwards every message of `input` to `output` unchanged.
pub fn relay(input: use Subscribe[RawMessage], output: use Publish[Bytes]) {
  Rcl.each(input, |m| {
    report(m)
    output.publish(m.cdr)
  })
}

pub fn main(type_name: String, from: String, to: String) {
  with Process {
    console <- Console
    {
      with Rcl(executor: Events), Node(name: "raw_relay") {
        qos = Qos.keep_last(10)
        with input = RawSubscription(topic: from, type_name:, qos:), output = RawPublisher(topic: to, type_name:, qos:) {
          relay(input, output)
        }
      }
    } escape {
      UnknownType(type_name:, reason:) -> console.print_error_line("unknown type #{type_name}: #{reason}")
    }
  }
}
```

The type support is found by name, as `ros2 topic` finds it. A name that is not installed, or not of
the form `pkg/msg/Name`, fails the open with `UnknownType(type_name:, reason:)`. A raw entity and a
typed one of the same topic and type are the same thing to the graph: a `Publisher[StringMsg]`
reaches a `RawSubscription` of `std_msgs/msg/String`, and the other way round. That holds over DDS
with any ROS 2 node, and in `TestRos`, where the raw entities route with the typed ones and
`MessageInfo` carries the virtual publish time. TestRos has no type support to look up, so it accepts
any well-formed name: `pkg/msg/Name`, `pkg/srv/Name` or `pkg/action/Name` in letters, digits and
underscores.

The bytes are not checked against the type. A publish shorter than the 4-byte CDR encapsulation
header fails with `RclError`; anything longer goes out as it is, and a typed subscriber that cannot
decode it fails with `CdrError` (in `Ros`, a callback's error ends the run). `RawSubscription.take`
never fails with `CdrError`, but `Subscribe` declares it, so callers still see it in the type.

In the `Ros` layer a raw topic is a value too. Its functions end in `_raw`, because a method call
finds the function of `Ros` by name, and `publish`, `on` and `latest` are the typed ones:

```emela
input = Ros.raw_topic(from, type_name)
output = Ros.raw_topic(to, type_name)
Ros.run("raw_relay", || {
  input.on_raw(|m| {
    report(m)
    output.publish_raw(m.cdr)
  })
  ()
})
```

`publish_raw(topic, cdr)`, `on_raw(topic, f)`, `latest_raw(topic)` and `close_raw(topic)` behave as
their typed counterparts. A `RawTopic` and a `Topic[M]` of the same name, type and QoS share the
node's reader and writer. The first use of a raw topic fails with `UnknownType` if its type is not
installed.

## Switching executors

Change one `with` item. Nothing else in the program, and nothing in node code, mentions the executor.

```emela
with Process, Rcl(executor: Events), Node(name: "ticker") { ... }   # event-driven
with Process, Rcl(executor: WaitSet), Node(name: "ticker") { ... }  # the Emela-native executor
```

- `Events` (event-driven): rmw on-new-data callbacks wake the waiting task directly from the DDS
  thread (no thread of ours, lowest latency); a timer wakes through a timerfd armed at its next
  call time (nanosecond resolution).
  An entity whose RMW answers RCL_RET_UNSUPPORTED is served by the wait set, alone.
- `WaitSet` (Emela-native): one C thread runs `rcl_wait` over the entities that tasks are waiting
  on; timers are rcl timers. Works with every RMW, sub-millisecond timer periods.

Both run node code the same way: the Emela scheduler is the executor; only the source of wake-ups
differs.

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
    with Node(name: "ticker") {
      with chatter = Publisher[StringMsg](topic: "chatter", qos: Qos.keep_last(10)), tick = Timer(period: Duration.milliseconds(500)) {
        with tasks = Task.Group {
          tasks.start(|| Ticker.tick_talk(chatter, tick))
          clock.sleep(1600)
          ros.shutdown()
        }
      }
    }
  })
  sent: List[StringMsg] = Sim.messages(world, "chatter")
  assert sent == [StringMsg(data: "Hello World: 1"), StringMsg(data: "Hello World: 2"), StringMsg(data: "Hello World: 3")]
}

@test
fn listener_prints_what_it_hears() {
  (_, lines) = State.run([], || {
    Rcl.simulate(|| {
      ros <- Ros
      clock <- Clock
      with TestConsole, Node(name: "listener") {
        with chatter = Subscription[StringMsg](topic: "chatter", qos: Qos.keep_last(10)), feed = Publisher[StringMsg](topic: "chatter", qos: Qos.keep_last(10)) {
          with tasks = Task.Group {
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
    with Node(name: "server") {
      with add = Service[AddTwoIntsRequest, AddTwoIntsResponse](name: "add_two_ints", qos: Qos.services()) {
        with tasks = Task.Group {
          tasks.start(|| AddTwoInts.serve_adds(add))
          with Node(name: "client") {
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
./run.sh run -- listener          # talker | listener | ticker | add_server | add_client | fusion
./run.sh run -- raw_relay std_msgs/msg/String /in /out   # or raw_relay_ros: the Ros layer
emela test                        # native, needs neither ROS headers nor libraries
emela test --target js            # same tests on Node.js
```
