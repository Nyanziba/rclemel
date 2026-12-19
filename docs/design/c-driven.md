# C-driven nodes

In C-driven mode, C owns `main` and the executor loop. Emela code runs only inside exported
functions that the loop calls, one launch per event. This is the native counterpart of
`@entry(Http.serve)`, where the host starts the program once per request.

The mode exists because of three rules of Emela 0.29 on the native target (spec v0.29.2). C cannot
take an Emela callback (E5201). `@entry(Http.serve)` is a compile error (E5203). An
`@export(c, "name")` fn can be called from C while no launch is running, and each call is its own
launch (16.7.6). So the loop lives in C and calls exports by name.

## Usage

The turtle of `src/examples/turtle.emel`, driven from C. The C driver holds the latest pose. Every
100 ms it calls the export `turtle_tick` with that pose and publishes what comes back.

```emela
# src/examples/turtle_driven.emel (imports left out)
pub const POSE: Topic[Pose] = Topic(name: "/turtle1/pose")
pub const CMD: Topic[Twist] = Topic(name: "/turtle1/cmd_vel")

pub fn node() -> String {
  Driven.table(
    "emela_turtle",
    [
      Driven.subscription(POSE, Qos.keep_last(10)),
      Driven.publisher(CMD, Qos.keep_last(10)),
      Driven.every(Duration.milliseconds(100), latest: POSE, call: "turtle_tick"),
    ],
  )
}

## The export `turtle_tick`: the latest pose in, one command out.
pub fn tick(pose: Bytes) -> Bytes {
  Driven.handle(pose, POSE, |p| [Driven.send(CMD, Turtle.steer(p))])
}
```

Exports must live in the entry module (E5102), so `src/main.emel` holds one line per export:

```emela
@export(c, "rclemel_node")
pub fn driven_node(name: String) -> String {
  name match {
    "echo"   -> EchoDriven.node()
    "turtle" -> TurtleDriven.node()
    _        -> ""
  }
}

@export(c, "turtle_tick")
pub fn turtle_tick(pose: Bytes) -> Bytes { TurtleDriven.tick(pose) }
```

Build and run:

```sh
./run.sh build
target/emela/native/main driven turtle         # Ctrl-C stops it with exit code 0
target/emela/native/main driven echo --ros-args -r chatter_upper:=shout
```

`steer` is the same function the effects-mode turtle uses, so its tests in `test/turtle_test.emel`
cover both modes.

What happens at run time:

1. C's `main` sees `driven`, calls `rclemel_node("turtle")` once and parses the table it returns.
2. C resolves every export the table names with `dlsym`, then creates the context, the node, the
   subscription, the publisher and the timer with rcl.
3. The loop waits on one `rcl_wait_set_t`. A message on `/turtle1/pose` replaces the latest pose. A
   timer tick calls `turtle_tick` with the latest pose and publishes each message of the reply.
4. On SIGINT or SIGTERM the loop ends, C finalizes every entity, shuts rcl down and exits with 0.

## When to use it

| | Effects mode (`Rcl(executor: Events)`, `WaitSet`) | C-driven mode |
|---|---|---|
| Owner of `main` and the loop | Emela | C |
| State between events | Emela values, `State`, tasks | the latest sample of each subscription, held in C |
| Waiting in node code | yes: `take`, `tick`, `call`, `sleep` | no |
| Services and clients | yes | not yet |
| Concurrency | `Task.Group`, `Task.all` | none, one event at a time |
| Tests without ROS | `TestRos` simulates the graph | each export is a plain fn |

Use the effects mode for nodes that keep state, wait, or call services. Use C-driven mode when the
loop has to be C, for example inside an existing C program, and the node logic is a pure function
of one message or of the latest samples. A controller that reads the latest pose is that kind of
node. A node that counts or filters over time is not, until the state extension below exists.

## Limits

Each limit comes from the spec at v0.29.2 and holds for every export.

- An export cannot suspend. Async in its R is E5202 (16.7.6), so it cannot sleep, take or wait.
- Each call is its own launch, and launches share no Emela state (12.7). State that outlives one
  event lives in C. Here that is the latest sample of each subscription.
- No callback and no Array crosses the boundary (E5201, E5204, 16.7.6). Exports take and return
  String, Bytes and scalars. That is why the table names exports by string.
- An export gets no host kind (12.7). It cannot open `Process`, so it cannot print. It reports a
  problem in its reply, and C prints it.
- A defect or an interruption in an export ends the process with exit code 101 or 130 (16.7.6).
  rcl is not shut down in that case.
- Calling an export while a launch runs on the same thread is a defect that ends the process.
  Calling one from another thread is unspecified (16.7.6). The next sections show why the driver
  does neither.

## The contract between Emela and C

Three things cross the boundary. Each is a String or a Bytes, and C parses each at the boundary.

### The table

C calls `char *rclemel_node(const char *name)` once, before `rcl_init`. The Emela side returns the
table of the node `name`, or `""` when there is none. `Driven.table` writes it. One line per entry,
fields separated by one space:

```text
node <ros-node-name>
publisher <topic> <type> <history> <depth> <reliability> <durability>
subscription <topic> <type> <history> <depth> <reliability> <durability> <export>|-
every <period-ms> <latest-topic> <export>
```

`<type>` is `Message.type_name()` of the topic's Emela type, such as `turtlesim_msgs/msg/Pose`. The
four QoS fields are the codes of `Rcl.Qos` that `rcl_shim.c` already reads. A `subscription` with an
export calls it once per message. An `every` line calls its export once per tick with the latest
sample of `<latest-topic>`. It skips ticks until the first sample arrives, so a handler never sees
"no pose yet". C rejects a table with an unknown line, a duplicate topic, an `every` whose topic has
no `subscription`, or an export that `dlsym` cannot find.

### Handler exports

Every handler export has one shape, `fn(Bytes) -> Bytes`. By the table of 12.4 its C prototype is
`em_bytes f(const uint8_t *cdr, size_t len)`. The argument is one CDR sample, encapsulation header
included. C frees the returned `data`.

### The reply

A reply is a sequence of records. Each record starts with a tag byte, and every length is a
little-endian `uint32`:

```text
'p' <topic-length> <topic> <cdr-length> <cdr>    publish <cdr> on <topic>
'e' <text-length> <text>                         print "<export>: <text>" to stderr
```

An empty reply publishes nothing. `Driven.send(topic, message)` encodes `message` with its
`Message` impl, so a `'p'` record always carries the type of its topic. `Driven.handle` decodes the
argument and turns a `CdrError` into an `'e'` record, so the export's E stays empty, as E4301
requires. C publishes a `'p'` record only on a topic the table declares as a `publisher`, and
prints an error for any other.

### The Emela side

```emela
# src/rcl/driven.emel (module Rcl.Driven)
pub type Topic[M](name: String)
pub opaque type Entry(line: String)
pub opaque type Out(topic: String, cdr: Bytes)

pub fn table(name: String, entries: List[Entry]) -> String
pub fn publisher[M: Message](topic: Topic[M], qos: Qos) -> Entry
pub fn subscription[M: Message](topic: Topic[M], qos: Qos) -> Entry
pub fn each[M: Message](topic: Topic[M], qos: Qos, call: String) -> Entry
pub fn every[M](period: Duration, latest: Topic[M], call: String) -> Entry

pub fn handle[I: Message](cdr: Bytes, from: Topic[I], f: fn(I) -> List[Out]) -> Bytes
pub fn send[M: Message](to: Topic[M], message: M) -> Out
pub fn reply(outs: List[Out]) -> Bytes
```

The table and the handler name a topic through the same `Topic[M]` const. A handler that decodes
`/turtle1/pose` as a Twist, or sends a Pose to `/turtle1/cmd_vel`, does not compile. The export
name is the one link the compiler cannot check: it appears once in `@export(c, "...")` and once in
the table. C checks it at start with `dlsym`, and a typo stops the program before `rcl_init`.

## One thread calls exports

The driver calls exports from the thread that runs `main`, one at a time, by construction:

1. The loop is single-threaded. `rcl_wait` returns on the main thread, and the main thread takes
   the samples, calls the timers and calls the exports.
2. The driver registers no rmw callback (`rcl_subscription_set_on_new_message_callback` and its
   siblings are never called). A Fast DDS thread never runs driver code.
3. The only other thread of the driver waits in `sigwait`. On SIGINT or SIGTERM it sets a flag and
   triggers a guard condition. It never calls an export. SIGINT and SIGTERM are blocked before
   `rcl_init`, so every DDS thread inherits the mask and the signal reaches only that thread.
4. An export cannot suspend (E5202), so each call returns before the loop moves on. No second call
   can start while one is in progress.

Every call goes through one function, `rcld_call`. It aborts with a message if it runs on a thread
other than the loop's or while another call is in progress. With the four points above it never
fires. It is there so that a future change that breaks the structure fails loudly instead of
reaching the unspecified case of 16.7.6. `driven_smoke.sh` also greps the driver for rmw callback
setters, for a second `pthread_create`, for an export call in the signal thread, and for an export
call that skips `rcld_enter`.

## How C gets `main`

The emitted C of every native build defines `main` (16.7.1), and 0.29 has no library output. So
`run.sh` passes three things in `EMELA_CC_ARGS`:

- `src/driven/rclemel_driven.c` as an extra C source, compiled in the same invocation as the
  emitted C, so `#include "emela.h"` finds the header.
- `-Wl,--wrap=main`. The reference to `main` in the C start-up files then resolves to `__wrap_main`
  in the driver. `__wrap_main` runs the driven loop for `main driven ...` and calls `__real_main`,
  the Emela `main`, for everything else.
- `-rdynamic`, so that `dlsym(RTLD_DEFAULT, name)` finds the exports.

One binary serves both modes, and every existing subcommand works as before. `--wrap` is a GNU ld
and lld option. ROS 2 on Linux has one of them.

## Alternatives considered

| Question | Chosen | Rejected, and why |
|---|---|---|
| Who writes the table | an export returns it, built from typed `Topic[M]` and `Qos` | a C header or a config file: the user writes C or a second format, and repeats the type names that `Message.type_name()` already knows |
| Where the reply goes | the reply names its topics (`Driven.send`) | one fixed output topic per export: a handler could not publish twice or on two topics, and errors would need a separate channel anyway |
| State between events | the latest sample per subscription, in C | a state blob that C threads through every call: more general, but no example needs it yet (see below) |
| How C finds `main` | `--wrap=main` in one binary | a second Pome: a path dependency needs a tagged version, `[external] allow`, and its own build |
| Timer without input | not offered | a timer that calls its export with empty Bytes: without state it can only publish constants |

The state blob is the natural next step. An export would take `(state: Bytes, event: Bytes)`, and
the reply would gain an `'s'` record with the new state, which C keeps for the next call. A node
that counts or filters fits then. The codec of the state is Emela code, so it stays testable.

## Toward native callbacks (emela spec 18.1 #38)

The table, the export names and `dlsym` exist only because C cannot hold an Emela function. Open
question 18.1 #38 asks for three things: the form of a function pointer and its context, how long C
may keep it, and how C reports that it no longer keeps it. rclemela needs a callback that C keeps
after the call that handed it over. This is a sketch of what such a callback would need. It is a
proposal, not a description of Emela.

**Form.** For each callback type the emitted C declares a struct with a typed function pointer
and an opaque context, with parameters by the table of 12.4:

```c
typedef struct em_fn_bytes_unit {           /* fn(Bytes) -> () */
  void (*call)(void *ctx, const uint8_t *data, size_t len);
  void *ctx;
} em_fn_bytes_unit;
```

An external `fn set_on_message(sub: Sub, f: fn(Bytes) -> ())` would then take
`(void *sub, em_fn_bytes_unit f)`.

**Lifetime.** Two kinds, chosen in the declaration:

- A `@borrowed` callback, a word 12.4 already has, is valid only during the external call. C may
  call it only on the runtime thread, inside that call.
- A kept callback, the default, is valid until C releases it. The closure and the launch that
  created it stay alive while C holds it. A held callback counts as a registration in the sense of
  16.7.5, so the launch does not stall while C holds one. Today `rcl_shim.c` emulates this with
  `em_after(RCLEM_KEEPALIVE_MS)`.

**Calls.** A kept callback is not called directly from another thread. C posts a call with
`em_post(f.ctx, args)` from any thread, as `em_complete_*` can be called from any thread today. The
runtime copies the arguments and runs the call on its own thread as a new fiber of the owning
launch, in arrival order. A callback posted this way returns `()`. A result goes back through a
`suspend fn` and its `em_task`, which already has a defined protocol. A direct `f.call(f.ctx, ...)`
stays legal on the runtime thread inside an external call or an `em_after` callback, where it runs
nested in the current launch.

**Release.** `em_release(f.ctx)`, exactly once, from any thread. A call posted before the release
still runs. A post after the release, or a second release, is a host mistake that aborts, as a
wrong task handle does today (12.6). If the owning launch ends while C still holds the callback, a
later post is discarded. An end of a launch with callbacks still held is reported like a leak.

**Effects.** The R of a kept callback contains at most Async and host kinds (E5003 already says
this). A defect in a posted call ends the owning launch, as a defect in a timer callback does
(12.5).

With these pieces the rmw on-new-data callback could post straight into the launch that owns the
node, and the slot table, the wake word and the keepalive registrations in `rcl_shim.c` would
reduce to one `em_post` per sample. C-driven mode would remain for programs where C owns the loop.
