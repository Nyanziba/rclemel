# rclemela

ROS 2 for [Emela](https://github.com/emela-lang/emela), as effects. Node code uses only effects, and
the executor is the handler the program opens: `Rcl(executor: Events)`, `Rcl(executor: WaitSet)`, or
`TestRos` in tests.

```emela
with Process, Rcl(executor: Events), Node(name: "talker") {
  with chatter = Publisher[StringMsg](topic: "chatter", qos: Qos.keep_last(10)) {
    chatter.publish(StringMsg(data: "Hello"))
  }
}
```

## The model

1. `Rcl(executor:)` is the ROS context and, being a handler, also the executor. `Events` wakes tasks
   from rmw callbacks and timerfds; `WaitSet` wakes them from one thread on `rcl_wait`.
2. `Node(name:)` and the entities (`Publisher`, `Subscription`, `Timer`, `Service`, `Client`) are
   `with` scopes. Leaving one destroys the entity, in the order rcl needs.
3. There are no callbacks. A task waits with a suspend operation (`take`, `tick`, `receive`,
   `call`); concurrency is `Task.Group` and `Task.all`.
4. Shutdown (SIGINT, SIGTERM, `ros.shutdown()`) fails every wait and every later operation with
   `Shutdown`, which `each`, `every` and `serve` treat as their normal end.
5. Underneath, the C shim (`src/rcl_shim.c`) turns each wait into one parked task with one wake
   protocol, and `TestRos` runs the same node code on an in-memory graph with virtual time.

The API is in [docs/design/usage.md](docs/design/usage.md); the reasons are in
[docs/design/rationale.md](docs/design/rationale.md).

## C-driven mode

`main driven <node>` runs a C `main` and `rcl_wait` loop instead. The loop calls typed Emela fns
through the entry adapters of `Rcl.Driven` (`@entry(Driven.on_tick)`), one launch per sample or
tick, and publishes what they send. Node logic is then a pure function of one message or of the
latest samples, with no state in Emela. See
[docs/design/c-driven.md](docs/design/c-driven.md) and `src/examples/turtle_driven.emel`.

## Build, run, test

Needs Linux, ROS 2 Lyrical in `/opt/ros/lyrical` (`setup/install_ros2_lyrical.sh`) and Emela 0.29.1
in `~/.emela/bin/emela`.

```sh
./run.sh build                  # native build, linked against rcl
./run.sh run -- listener        # and in another shell: ./run.sh run -- talker
./run.sh run -- ticker_ws       # the same node on the WaitSet executor; see src/main.emel for all
./run.sh test                   # node logic on TestRos: no ROS graph needed
target/emela/native/main driven turtle    # the turtle again, driven from C
```

## Checks

- `./verify.sh` runs `emela check`, the tests on the js and native targets, the native build, gcc
  `-Wall -Wextra` on the shim and a smoke test over Fast DDS (`ROS_DOMAIN_ID=57`, SHM).
- `./stress.sh [rounds]` loads the wake protocol: cancels racing completions, SIGINT mid-stream, a
  backlog beside a timer. `ONLY=regex` picks scenarios. For a TSan build, run
  `EMELA_CC_EXTRA="-fsanitize=thread -g" ./run.sh build` first.
- `./faults.sh` drives the shim's error paths against the real rcl by LD_PRELOAD fault injection.
- `./driven_smoke.sh` checks C-driven mode: the driver's structure, its command line, echo against
  demo_nodes_cpp and the turtle against turtlesim (`ROS_DOMAIN_ID=59`).
