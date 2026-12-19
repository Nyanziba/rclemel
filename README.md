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

## Topics as values: the Ros layer

`Ros` (`src/ros.emel`) is a layer on top of these effects for nodes written with callbacks. A topic
is a value, and the node opens what a call needs on first use:

```emela
const POSE: Topic[Pose] = Ros.topic("/turtle1/pose")
const CMD: Topic[Twist] = Ros.topic("/turtle1/cmd_vel")

pub fn main() {
  with Process {
    Ros.run("emela_turtle", || {
      Ros.every(Duration.milliseconds(100), || CMD.publish(Turtle.steer(POSE.latest())))
      ()
    })
  }
}
```

Callbacks run as tasks until Ctrl-C, and `Ros.simulate` runs the same body on TestRos. The design is
in [docs/design/ros-api.md](docs/design/ros-api.md); `./run.sh run -- turtle_ros` runs the example.

## Build, run, test

Needs Linux, ROS 2 Lyrical in `/opt/ros/lyrical` (`setup/install_ros2_lyrical.sh`) and Emela 0.29.1
in `~/.emela/bin/emela`.

```sh
./run.sh build                  # native build, linked against rcl
./run.sh run -- listener        # and in another shell: ./run.sh run -- talker
./run.sh run -- ticker_ws       # the same node on the WaitSet executor; see src/main.emel for all
./run.sh test                   # node logic on TestRos: no ROS graph needed
```

## Security (SROS2)

`Rcl` hands the program's arguments to `rcl_init`, so SROS2 works the same way as for an rclcpp node.
Create a keystore and one enclave per node with `ros2 security`. Then set the security variables
and give each process its enclave:

```sh
ros2 security create_keystore ~/keystore
ros2 security create_enclave ~/keystore /talker_listener/talker
export ROS_SECURITY_KEYSTORE=$HOME/keystore ROS_SECURITY_ENABLE=true ROS_SECURITY_STRATEGY=Enforce
./run.sh run -- talker --ros-args --enclave /talker_listener/talker
```

Under `Enforce`, these mistakes make `Rcl` or the entity fail with an `RclError`:

- An enclave that does not exist fails in init with `rcl_init: SECURITY ERROR: ...`.
- No `--enclave` means enclave `/`, which has no keys. It fails with
  `rcl_node_init: couldn't find all security files!`.
- A topic that the enclave's permissions do not allow fails when the entity opens, for example
  `rcl_subscription_init: create_datareader() could not create data reader ...`. Fast DDS, the
  default RMW, checks local permissions when it creates a reader or writer. The program ends with
  that error instead of running and receiving nothing.

## Checks

- `./verify.sh` runs `emela check`, the tests on the js and native targets, the native build, gcc
  `-Wall -Wextra` on the shim and a smoke test over Fast DDS (`ROS_DOMAIN_ID`, 57 by default, SHM).
- `./stress.sh [rounds]` loads the wake protocol: cancels racing completions, SIGINT mid-stream, a
  backlog beside a timer. `ONLY=regex` picks scenarios. For a TSan build, run
  `EMELA_CC_EXTRA="-fsanitize=thread -g" ./run.sh build` first.
- `./faults.sh` drives the shim's error paths against the real rcl by LD_PRELOAD fault injection.
- `./security_smoke.sh` runs Emela and rclcpp demo nodes under SROS2 `Enforce` (`ROS_DOMAIN_ID`, 77
  by default). It checks that secured nodes talk in both directions. It also checks that an
  unsecured listener gets nothing, that a secured listener gets nothing from a talker signed by
  another CA, and that the three errors above happen.
