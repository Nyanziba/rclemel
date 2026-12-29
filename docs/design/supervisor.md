# The supervisor: start, watch and restart node processes

Issue #42. The supervisor is a resident process. It reads a config file, starts one OS process per
entry, restarts the ones that exit by the entry's policy, records why each one exited, and takes
`start`, `stop`, `restart` and `status` commands as ROS services. #32 (rewire from YAML while
running, rebuild when needed) builds on it: a config change becomes commands to the same per-node
state machine.

## Usage

```sh
./run.sh build
./target/emela/native/main supervise examples/supervisor.json     # Ctrl-C stops every child, then exits 0
ros2 service call /supervisor/status std_srvs/srv/Trigger           # JSON in .message
ros2 service call /supervisor/talker/restart std_srvs/srv/Trigger
```

```json
{
  "log_dir": "supervisor_logs",
  "nodes": [
    { "name": "talker", "cmd": ["target/emela/native/main", "talker"],
      "respawn": "on_failure", "respawn_delay_ms": 1000, "respawn_max_retries": 3 },
    { "name": "listener", "cmd": ["ros2", "run", "demo_nodes_cpp", "listener"],
      "respawn": "always", "stop_timeout_ms": 5000 },
    { "name": "tool", "cmd": ["sh", "-c", "exec my_tool"], "autostart": false }
  ]
}
```

| Field | Default | Meaning |
| --- | --- | --- |
| `log_dir` | `supervisor_logs` | Each node's stdout and stderr go to `<log_dir>/<name>.log` (appended, with a header line per start). Exits go to `<log_dir>/events.jsonl`. No U+0000. |
| `name` | required | `[A-Za-z][A-Za-z0-9_]*`, at most 64 characters, unique. Also the service namespace `~/<name>/`. |
| `cmd` | required | argv, run with `execvp` (no shell). Not empty; no argument holds a newline or U+0000. |
| `autostart` | `true` | Start when the supervisor starts. |
| `respawn` | `never` | `never`, `on_failure` (exit code not 0, or killed by a signal), `always`. |
| `respawn_delay_ms` | `1000` | Wait before a restart. At least 0. |
| `respawn_max_retries` | `-1` | Automatic restarts since the last manual `start` or `restart` before the node is `failed`. A long healthy run does not reset the count; only a manual `start` or `restart` does. ros2 launch's `respawn_max_retries` does not reset either. `-1` is no limit; at least -1. |
| `stop_timeout_ms` | `5000` | Grace after SIGINT before SIGTERM, and after SIGTERM before SIGKILL. At least 1. |

The control services, all `std_srvs/srv/Trigger`, under the supervisor node (`/supervisor` unless
remapped with `--ros-args -r __node:=...`):

- `~/<name>/start`, `~/<name>/stop`, `~/<name>/restart`. `success` is true when the command is
  accepted. `message` names the resulting state.
- `~/status`. `message` is JSON: per node its state, pid, start count, retry count, last exit
  (reason, time, uptime) and log path.

## Relation to ros2 launch

A separate tool, not launch-file compatible. A launch file is a Python program, and running it
needs the launch runtime. The supervisor runs any command, so one entry can be `ros2 launch ...`
when a whole launch file should live and die as one unit. The config borrows launch's vocabulary
where the meaning is the same: `respawn`, `respawn_delay`, `respawn_max_retries`, and the stop
sequence SIGINT, then SIGTERM, then SIGKILL with a timeout between each, as launch's
`sigterm_timeout` and `sigkill_timeout`. `respawn` takes three values instead of launch's boolean
because "restart only on failure" is the common need.

What launch does and the supervisor does not: substitutions, conditions, event handlers, includes,
parameters and remapping as structured fields (put `--ros-args ...` in `cmd`).

## Shape

Two layers, split at the process boundary.

1. `Supervisor.Model`, pure. The per-node state machine as a reducer:
   `step(proc, event, now) -> (proc, actions)`. Events are commands (`Start`, `Stop`, `Restart`),
   `Spawned(pid)`, `SpawnFailed(reason)`, `Exited(exit)` and `Tick`. Actions are `Spawn`,
   `Signal(pid, signal)` and `Report(exit record, failure)`. The restart policy, the retry count, the
   stop escalation and its deadlines live here and nowhere else. Tests run on js and native with
   no processes.
2. The shell. `Supervisor.Proc` is a small POSIX C helper (`spawn`, `signal`, `reap`, `tail`),
   reached through the `Processes` effect and its `Posix` handler: an external is callable only
   inside a handler of its own module, and an effect whose operations all return at once keeps the
   functions that use it free of task switches.
   `Supervisor` opens the ROS node and services, owns the process table in one `State`, and has
   one write path: `dispatch(name, event)` reads the table, runs `step`, and when the actions hold
   `Spawn` it forks right there and steps `Spawned(pid)` or `SpawnFailed(reason)`, which never ask
   for another spawn. Then it writes the table once, and only after that sends the signals and
   writes the reports. The runtime may switch tasks at any call to a function that can suspend,
   not only at a suspend operation, and a report reaches a file append. Everything from the read to
   the write is an effect operation that returns at once or a pure function, so no task switch can
   land there: no other task sees the table between them, a node is never spawned twice, and every
   pid is in the table before anything can interrupt the task. A 100 ms timer reaps exited
   children with `waitpid(WNOHANG)` and sends `Tick`.

States:

| State | Start | Stop | Restart | Exited | Tick |
| --- | --- | --- | --- | --- | --- |
| Stopped | spawn | - | spawn | - | - |
| Running(pid) | - | SIGINT, Stopping | SIGINT, Stopping then start | Report; by policy Backoff, Stopped or Failed | - |
| Stopping(pid, step, deadline) | then start | then stop | then start | Report (not a failure); Stopped, or spawn if "then start" | past deadline: SIGTERM, then SIGKILL |
| Backoff(until) | spawn | Stopped | spawn | - | past until: spawn |
| Failed(reason) | spawn | - | spawn | - | - |

An exit during Stopping is never a failure and never triggers a respawn, but it is reported with
`failure` false, so manual stops, restarts and the shutdown show in `events.jsonl`. Its uptime
counts from the start, not from the stop command. A manual start resets the retry count.
`Spawned` moves to Running. `SpawnFailed` (fork failed, for example EAGAIN, or the log is not
writable) follows the policy like a failed exit, so a transient failure backs off and retries;
with `respawn: never` it moves to Failed. It writes a stderr line but no event, since nothing ran.
A failed `exec` is not a spawn failure: the child writes `exec <argv0>: errno <n>` to its log and
exits 127, so it is an exit like any other and follows the policy.

The child: its own process group (stop signals reach the whole tree, and a terminal Ctrl-C reaches
only the supervisor), every signal back to its default action and an empty signal mask, stdout and stderr on its log
file, every other descriptor closed, and `PR_SET_PDEATHSIG` so it gets SIGTERM if the supervisor
dies. After the leader is reaped the supervisor sends SIGKILL to the group, so a node's leftover
children do not outlive it.

An exit goes to stderr as one line (`[supervisor] crasher: exit code 3 after 302ms; backoff`) and
to `events.jsonl` as one JSON object: `node`, `at`, `reason`, `exit_code` or `signal`, `uptime_ms`,
`failure`, `next` (the state when the line is written; after a restart that is the new run),
`retries`, and `tail` (the last 4 KiB of the node log, on a
failure only, else null). A child that `waitpid` reports as already reaped (ECHILD) is recorded as
exit code -1.

On shutdown (SIGINT, SIGTERM) the services end, every node gets `Stop`, and the supervisor keeps
ticking until no node is Running or Stopping. During that drain it ignores further SIGINT and
SIGTERM, so a second Ctrl-C does not end it halfway and orphan the children; it finishes stopping.
SIGKILL is the way out. The same stop runs when the supervisor ends on an
RclError (a service that cannot open, for one), which then ends `main` with that error. A request
that cannot be decoded, or whose client left before the response, costs one stderr line and the
supervisor goes on. A SIGKILL of the supervisor skips that: direct
children get SIGTERM from the kernel, grandchildren get nothing.

## Decisions and alternatives

- **C helper, not Emela.** Emela 0.29.1 std has no way to start or wait for a process:
  `Std.Process` holds only args, stdin, stdout, stderr and the exit code, and `process.c` has no
  `fork`, `exec` or `wait`. The helper is POSIX only and lives apart from `rcl_shim.c`.
- **Polling, not a watcher thread.** The alternative was a C thread (or pidfd) that wakes an Emela
  task through the shim's wake protocol when a child exits. It reacts sooner, but it puts process
  code into the shim that every other change edits, and moves part of the state machine into C
  where the tests cannot reach it. A 100 ms `waitpid(WNOHANG)` over a few dozen children costs
  nothing measurable, and exit latency of 100 ms does not matter for restarts.
- **One state, one write path, not a command queue.** A single owner task fed by a queue with a
  reply channel per command would also avoid sharing. It needs a reply value per request and a
  select over many services. Since `dispatch` calls nothing that can suspend between its read and
  its write, it is already atomic under the cooperative scheduler, so the shared `State` has one
  writer in practice.
- **Per-node Trigger services, not one command service.** No stock ROS service carries a string
  in and a string out with a fitting name, and a custom interface package needs a rosidl build.
  Per-node services use a stock type, are listed by `ros2 service list`, and need no argument
  parsing. #32 adds a node by starting one more task.
- **JSON now, YAML next.** `emela-lang/x` `x/yaml` does not build on native yet (x#48 is open).
  The config is parsed with `Std.Json.parse` into `Dynamic` and decoded by hand into typed specs,
  so switching to YAML replaces the one parse call.
- **Logs as files.** The child writes straight to its log file; the supervisor holds no pipes and
  no reader tasks. On an abnormal exit the supervisor reads the last 4 KiB of the log into the
  event record (non-ASCII bytes become `?`).

## Not done here

- Environment and working directory per node (children inherit the supervisor's).
- A WebSocket control surface, reload of the config file, and #32's rebuild.
- Health checks beyond "the process is alive" (#34).
- A monotonic clock. Deadlines use the wall clock (Std has no monotonic clock in 0.29.1), so a
  clock step at boot can cut a stop grace period short or delay a respawn. A follow-up should
  expose CLOCK_MONOTONIC from `proc.c`.
- A child stuck in uninterruptible sleep (D state) ignores even SIGKILL, and shutdown waits for it
  forever.
