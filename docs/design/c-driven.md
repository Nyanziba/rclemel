# C-driven nodes

In C-driven mode, C owns `main` and the executor loop. Emela code runs only when the loop calls an
exported function, one launch per event. The exports are entry adapters (spec 12.8), the mechanism
that `Std.Http.serve` uses on the js target: the library declares an `@export` fn whose first
parameter is a function, and the program writes `@entry(Adapter)` on a typed fn of its entry
module. Emela 0.29.1 compiles this on the native target as it is. No compiler change is needed.

The mode exists because of three rules of Emela 0.29 on the native target (spec v0.29.2). C cannot
take an Emela callback (E5201). `@entry(Http.serve)` is a compile error (E5203). An exported fn can
be called from C while no launch is running, and each call is its own launch (16.7.6). So the loop
lives in C, and C calls the adapters by their export names.

## Usage

The turtle of `src/examples/turtle.emel`, driven from C. The C driver holds the latest pose. Every
100 ms it hands that pose to `tick` and publishes what `tick` sends.

```emela
# src/examples/turtle_driven.emel (imports left out)
pub const POSE: Topic[Pose] = Topic(name: "/turtle1/pose")
pub const CMD: Topic[Twist] = Topic(name: "/turtle1/cmd_vel")

pub fn table() -> Table {
  Driven.table(
    "emela_turtle",
    [
      Driven.subscription(POSE, Qos.keep_last(10)),
      Driven.publisher(CMD, Qos.keep_last(10)),
      Driven.every(Duration.milliseconds(100), latest: POSE),
    ],
  )
}

## The latest pose in, one command out.
pub fn tick(pose: Pose) -> List[Out] {
  [Driven.send(CMD, Turtle.steer(pose))]
}
```

`@entry` goes on a fn of the entry module (E5102), so `src/main.emel` binds the handlers:

```emela
@entry(Driven.on_start)
pub fn driven_node(name: String) -> Option[Table] {
  name match {
    "echo"   -> Some(EchoDriven.table())
    "turtle" -> Some(TurtleDriven.table())
    _        -> None
  }
}

@entry(Driven.on_message)
pub fn driven_message(m: StringMsg) -> List[Out] { EchoDriven.upper(m) }

@entry(Driven.on_tick)
pub fn driven_tick(pose: Pose) -> List[Out] { TurtleDriven.tick(pose) }
```

The handler's parameter type picks the decoder. `driven_tick` takes a `Pose`, so the adapter decodes
the CDR as a `Pose`. A handler sends with `Driven.send(topic, message)`, which accepts only a
message of the topic's type. `steer` is the same function the effects-mode turtle uses, so its tests
in `test/turtle_test.emel` cover both modes.

Build and run:

```sh
./run.sh build
target/emela/native/main driven turtle         # Ctrl-C stops it with exit code 0
target/emela/native/main driven echo --ros-args -r chatter_upper:=shout
```

What happens at run time:

1. C's `main` sees `driven` and calls `rclemel_on_start("turtle")`. The adapter calls
   `driven_node("turtle")` and returns the table as text.
2. C parses the table and resolves the adapters it names with `dlsym`. It calls each handler once
   with no bytes, and the handler answers with the type it takes. A type that differs from the
   table stops the program here, before `rcl_init`.
3. C creates the context, the node, the subscription, the publisher and the timer with rcl.
4. The loop waits on one `rcl_wait_set_t`. A message on `/turtle1/pose` replaces the latest pose. A
   tick calls `rclemel_on_tick` with the latest pose and publishes each message of the reply.
5. On SIGINT or SIGTERM the loop ends, C finalizes every entity, shuts rcl down and exits with 0.

## When to use it

| | Effects mode (`Rcl(executor: Events)`, `WaitSet`) | C-driven mode |
|---|---|---|
| Owner of `main` and the loop | Emela | C |
| State between events | Emela values, `State`, tasks | the latest sample of each subscription, held in C |
| Waiting in node code | yes: `take`, `tick`, `call`, `sleep` | no |
| Services and clients | yes | not yet |
| Handlers per program | any number | one per adapter: `on_message` and `on_tick` |
| Concurrency | `Task.Group`, `Task.all` | none, one event at a time |
| Tests without ROS | `TestRos` simulates the graph | handlers and adapters are plain fns |

Use the effects mode for nodes that keep state, wait, or call services. Use C-driven mode when the
loop has to be C, for example inside an existing C program, and the node logic is a pure function
of one message or of the latest samples. A controller that reads the latest pose is that kind of
node. A node that counts or filters over time is not, until the state extension below exists.

## Limits

Each limit comes from the spec at v0.29.2 or was measured with emela 0.29.1 on the native target.

- A handler cannot suspend. Async in the R of an export is E5202 (16.7.6), and that holds for an
  entry adapter too. Measured: with an adapter whose function type allows `Async` and `ProcessHost`,
  a handler that sleeps and a handler that only prints inside `with Process()` both fail with E5202.
  With `uses {}`, as in `Rcl.Driven`, both fail earlier with E5105. So a handler cannot print. It
  reports a problem in its reply, and C prints it.
- Each call is its own launch, and launches share no Emela state (12.7). State that outlives one
  event lives in C. Here that is the latest sample of each subscription.
- No callback and no Array crosses the boundary (E5201, E5204, 16.7.6). The adapters take and
  return String and Bytes.
- An adapter has fixed export names, and two exports with the same name are E5103. So a program has
  at most one `@entry(Driven.on_message)` and one `@entry(Driven.on_tick)`. A second message
  handler needs a second adapter. An adapter may live in any module and is three lines, but
  `Rcl.Driven` does not offer a table builder that names another adapter yet.
- A defect or an interruption in a handler ends the process with exit code 101 or 130 (16.7.6).
  rcl is not shut down in that case.
- Calling an export while a launch runs on the same thread is a defect that ends the process.
  Calling one from another thread is unspecified (16.7.6). The section "One thread calls exports"
  shows why the driver does neither.

## The contract between Emela and C

Three adapters cross the boundary. C finds each by its export name with `dlsym`:

| Adapter | C prototype | Called |
|---|---|---|
| `Driven.on_start` | `char *rclemel_on_start(const char *name)` | once, before `rcl_init` |
| `Driven.on_message` | `em_bytes rclemel_on_message(const uint8_t *cdr, size_t len)` | once per sample of an `each` subscription |
| `Driven.on_tick` | `em_bytes rclemel_on_tick(const uint8_t *cdr, size_t len)` | once per tick of an `every` timer, with the latest sample |

The prototypes follow the table of 12.4. C frees every returned String and `em_bytes`.

### The table

`on_start` returns the table of the node `name`, or `""` when the `@entry` fn returns `None`. One
line per entity, fields separated by one space:

```text
node <ros-node-name>
publisher <topic> <type> <qos>
subscription <topic> <type> <qos> <export>|-
every <period-ms> <latest-topic> <export>
refused <topic>: <why>
```

`<qos>` is eight fields: `<history> <depth> <reliability> <durability> <deadline-ms> <lifespan-ms>
<liveliness> <lease-ms>`.

`<type>` is `Message.type_name()` of the topic's Emela type, such as `turtlesim_msgs/msg/Pose`. The
QoS fields are the codes of `Rcl.Qos` that `rcl_shim.c` already reads (-1 for Unlimited), and C
builds the whole profile from them, with no rmw default. A QoS that `Qos.check` refuses becomes a
`refused` line, and C reports it and creates nothing. `Driven.each` writes
`rclemel_on_message` as the export, `Driven.every` writes `rclemel_on_tick`, and
`Driven.subscription` writes `-`. An `every` line skips ticks until the first sample arrives, so a
handler never sees "no pose yet". C rejects a table with an unknown line, a duplicate topic, an
`every` whose topic has no `subscription`, or an export that `dlsym` cannot find in the program.

### The reply

A reply is a sequence of records. Each record starts with a tag byte, and every length is a
little-endian `uint32`:

```text
'p' <topic-length> <topic> <cdr-length> <cdr>    publish <cdr> on <topic>
'e' <text-length> <text>                         print "<export>: <text>" to stderr
't' <type-length> <type>                         the answer to a call with no bytes
```

An empty reply publishes nothing. `Driven.send` encodes the message with its `Message` impl, so a
`'p'` record always carries the type of its topic. The adapter turns a `CdrError`, and any failure
of the handler, into an `'e'` record, so the export's E stays empty, as E4301 requires. C publishes
a `'p'` record only on a topic the table declares as a `publisher`, and prints an error for any
other. A CDR sample is never empty, because its 4-byte encapsulation header is always there, so a
call with no bytes is free to mean "which type do you take".

### The Emela side

```emela
# src/rcl/driven.emel (module Rcl.Driven)
pub type Topic[M](name: String)
pub opaque type Table(name: String, lines: List[String])
pub opaque type Entry(line: String)
pub opaque type Out(topic: String, cdr: Bytes)

pub fn table(name: String, entries: List[Entry]) -> Table
pub fn publisher[M: Message](topic: Topic[M], qos: Qos) -> Entry
pub fn subscription[M: Message](topic: Topic[M], qos: Qos) -> Entry
pub fn each[M: Message](topic: Topic[M], qos: Qos) -> Entry
pub fn every[M](period: Duration, latest: Topic[M]) -> Entry
pub fn send[M: Message](to: Topic[M], message: M) -> Out
pub fn reply(outs: List[Out]) -> Bytes

@export(c, "rclemel_on_start")
pub fn on_start[E](app: fn(String) -> Option[Table] fails E uses {}, name: String) -> String
@export(c, "rclemel_on_message")
pub fn on_message[M: Message, E](app: fn(M) -> List[Out] fails E uses {}, cdr: Bytes) -> Bytes
@export(c, "rclemel_on_tick")
pub fn on_tick[M: Message, E](app: fn(M) -> List[Out] fails E uses {}, latest: Bytes) -> Bytes
```

The table and the handlers name a topic through the same `Topic[M]` const, so a handler cannot
send a Pose to `/turtle1/cmd_vel`. The input side is checked at start instead: the handler's
parameter type and the table's type for its topic must agree, or C stops before `rcl_init`.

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

Every call goes through `rcld_enter`. It aborts with a message if it runs on a thread other than
the loop's or while another call is in progress. With the four points above it never fires. It is
there so that a future change that breaks the structure fails loudly instead of reaching the
unspecified case of 16.7.6. `driven_smoke.sh` also greps the driver for rmw callback setters, for a
second `pthread_create`, for an export call in the signal thread, and for an export call that skips
`rcld_enter`.

## How C gets `main`

The emitted C of every native build defines `main` (16.7.1), and 0.29 has no library output. So
`run.sh` passes three things in `EMELA_CC_ARGS`:

- `src/driven/rclemel_driven.c` as an extra C source, compiled in the same invocation as the
  emitted C, so `#include "emela.h"` finds the header.
- `-Wl,--wrap=main`. The reference to `main` in the C start-up files then resolves to `__wrap_main`
  in the driver. `__wrap_main` runs the driven loop for `main driven ...` and calls `__real_main`,
  the Emela `main`, for everything else.
- `-rdynamic`, so that `dlsym(RTLD_DEFAULT, name)` finds the exports. The driver also checks with
  `dladdr` that each name resolves inside the program and not in a library such as libc.

One binary serves both modes, and every existing subcommand works as before. `--wrap` is a GNU ld
and lld option. ROS 2 on Linux has one of them.

## Alternatives considered

| Question | Chosen | Rejected, and why |
|---|---|---|
| How C reaches a handler | entry adapters with fixed export names; the handler is a typed fn | one plain `@export` per handler, named in the table (the first version of this branch): any number of handlers, but each one takes and returns Bytes and repeats its export name in the table |
| Who writes the table | an `@entry` fn returns it, built from typed `Topic[M]` and `Qos` | a C header or a config file: the user writes C or a second format, and repeats the type names that `Message.type_name()` already knows |
| Where the reply goes | the reply names its topics (`Driven.send`) | one fixed output topic per handler: a handler could not publish twice or on two topics, and errors would need a separate channel anyway |
| State between events | the latest sample per subscription, in C | a state blob that C threads through every call: more general, but no example needs it yet (see below) |
| How C finds `main` | `--wrap=main` in one binary | a second Pome: a path dependency needs a tagged version, `[external] allow`, and its own build |
| Timer without input | not offered | a timer that calls its handler with no sample: without state it can only publish constants |

Entry adapters cost one thing: a handler per adapter per program. They buy typed handlers that a
test calls with typed values, a decoder chosen by the compiler, and export names that the library
owns. For the two example nodes that trade is clearly worth it. A node with several message
handlers needs either more adapters or a table builder that names them, which is a small addition
to `Rcl.Driven` and none to the C driver, since the table already carries export names.

The state blob is the natural next step. A handler would take `(state, message)`, and the reply
would gain an `'s'` record with the new state, which C keeps for the next call. A node that counts
or filters fits then. The codec of the state is Emela code, so it stays testable.

## Toward native callbacks (emela spec 18.1 #38)

The table, the fixed adapters and `dlsym` exist only because C cannot hold an Emela function. An
entry adapter is already a narrow kind of callback. The program hands C one typed fn per adapter,
and C may call it for the life of the process. Open question 18.1 #38 asks for three things: the
form of a function pointer and its context, how long C may keep it, and how C reports that it no
longer keeps it. rclemela needs a callback that C keeps after the call that handed it over, and
any number of them per program. This is a sketch of what such a callback would need. It is a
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
