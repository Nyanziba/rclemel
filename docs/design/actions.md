# Actions

Design for issue #10. `src/rcl/action.emel` is the module `Rcl.Action`. `src/examples/fibonacci.emel`
uses it, and `test/action_test.emel` tests it on TestRos.

## Usage

```emela
import ExampleInterfaces.{FibonacciFeedback, FibonacciGoal, FibonacciResult}
import Rcl.Action
import Rcl.Action.{ActionClient, ActionServer, Canceled, GoalControl, Succeeded}

with fib = ActionServer[FibonacciGoal, FibonacciResult, FibonacciFeedback](name: "fibonacci") {
  Action.serve(fib, |goal| goal.order <= 40, |goal| {
    control <- GoalControl[FibonacciFeedback]
    control.feedback(FibonacciFeedback(sequence: [0, 1, 1]))
    if control.is_canceling() { Canceled(FibonacciResult(sequence: [0, 1, 1])) } else { Succeeded(...) }
  })
}

with fib = ActionClient[FibonacciGoal, FibonacciResult, FibonacciFeedback](name: "fibonacci") {
  fib.wait_for_server()
  outcome = Task.timeout(5000, || Action.send(fib, FibonacciGoal(order: 5), |f| show(f.sequence)))
}
```

- `Action.serve` is the server loop, like `Rcl.serve`. `accept` decides each goal. `execute` runs each
  accepted goal in its own task and returns `Succeeded`, `Canceled` or `Aborted` with the result.
  It ends normally at shutdown. A goal whose `execute` fails ends Aborted with an empty result, and
  the server goes on. A defect in `execute` aborts the goal and then ends the program. A request
  that does not decode is dropped, and so is an answer the client is
  no longer there to take. rclcpp logs both.
- Inside `execute`, `GoalControl[F]` publishes feedback and says whether a cancel request was
  accepted. The server accepts every cancel request for a goal that is still running, so `execute`
  decides how to stop.
- `Action.send` sends the goal, runs the callback on each feedback, and returns the `Outcome`. A
  goal that the server does not accept fails with `GoalRejected`.
- Interrupting the task that runs `send` cancels the goal. That covers `Task.timeout`, the end of a
  group, and a failed sibling. The release of a scope inside `send` sends the cancel request and
  waits up to `CANCEL_WAIT_MS` (1 s) for the answer.
- `send_goal`, `feedback` and `result` on `CallAction` and `Action.cancel` are the steps of `send`
  for callers that want them one at a time.
- One task at a time may run `send` on a client, the rule for every subscription. A second is a
  defect on `Rcl`. `send_goal` and `result` may run in several tasks at once.
- `wait_for_server` waits for the three services and for a publisher on the feedback topic, as
  `rcl_action_server_is_available` does. The client opens no status subscription, so it checks
  only feedback.

## The shape

An action is three services and two topics under `<name>/_action/`: `send_goal`, `cancel_goal` and
`get_result`, then `feedback` and `status`. rcl_action creates the same five entities with the same
names, types and QoS. `ActionServer` and `ActionClient` open them through `Port`, as the `Ros` layer
opens its entities. No C changes, and every context (`Events`, `WaitSet`, `TestRos`) runs actions
with the wake protocol it already has.

rcl_action also keeps the server's goal bookkeeping. Here that is the `Goals` table in
`State[Goals]`:

- `next_phase` is `rcl_action_transition_goal_state` as a match table, with one more row. A goal
  that returns `Canceled` without a cancel request ends Aborted, where rclcpp throws.
- `named_by` and `decide_cancel` are `rcl_action_process_cancel_request`. Only a request by goal id
  alone can answer UNKNOWN_GOAL_ID or GOAL_TERMINATED. Every other request answers ERROR_NONE, even
  when it names no goal.
- A goal id that the server already has is rejected, as `rcl_action_accept_new_goal` refuses it.
- `status_array` is `rcl_action_get_goal_status_array`.
- `expire` drops results after `RESULT_TIMEOUT_MS` (10 s, rcl_action's default).

rcl_action does not hold result requests that come before a goal ends. rclcpp does that, and so
does `Goals`: each entry keeps its waiting requests and, once the goal ends, the encoded answer.

`serve` runs three tasks, one per service, and one task per goal. They share `State[Goals]`. Each
task waits on one entity, so the rule of one waiter per entity holds. `send` waits on two entities,
the feedback subscription and the result call. It runs the feedback loop as a task beside the
result call and ends the group when the result arrives.

The generic parts stay in handler operations. Decoding a `G` or encoding an `R` happens after the
wait loop, as in `Subscription.take`, which avoids the 0.29.1 native bug with trait methods on type
parameters inside `loop`. The wire wrappers (`Fibonacci_SendGoal_Request` and the others) are
written with `Cdr.write_struct`, so `int8 status` followed by the result keeps its alignment.

A server must answer a result request for a goal it does not know, with status UNKNOWN and an empty
result. Emela has no `Default` trait, so `Cdr.Struct` gains `zero`, which returns the generated
`default_t()`.

Goal ids are random UUIDs from `SystemRandom`, opened inside `send_goal`. Node code does not need a
`Random` effect.

## Synthesis decision

Two shapes were compared.

- **A. rcl_action in the shim.** One slot per action server and one per client. The shim converts
  CDR to typed structs for every `rcl_action_take_*` and `rcl_action_send_*`. Waits are keyed per
  sub-client, and feedback is filed per goal in C. The wait thread learns `rcl_action_wait_set_add_*`.
- **B. Actions over the existing entities** (this change).

B won. The wire is the same, because rcl_action is these five entities. A still needs every rule of
`Goals` in Emela, because TestRos has no rcl. So A is B plus a second copy of the state machine in C,
around 15 new `Port` operations, and changes to the wake protocol, `wait_main` and `slot_close`. Many
branches edit those parts of the shim at once. Taken from A: the names, types and QoS that
rcl_action uses, and its cancel policy and expiry.

One thing A gives for free is missing here. rcl_action resolves the action name with
`rcl_node_resolve_name` before it appends `/_action/...`, so `-r fibonacci:=other` remaps an rclcpp
action. Here each of the five names is resolved on its own, so namespaces work but a remapping rule
for the action name does not. Fixing it needs one shim call that resolves a name.

## Tradeoffs accepted

- We accept one waiter for feedback per client, the rule for every subscription. Two goals that
  both follow feedback need two clients. In exchange, the client needs no feedback table in C.
- We accept that a `send` interrupted before the goal response arrives does not cancel the goal.
  Once the goal is accepted, the interrupt cancels it. rclcpp could cancel such a goal only by
  stamp or with cancel-all.
- We accept that the server accepts every cancel request. A policy callback is one more parameter
  of `serve` once a node needs one.
- We accept that `Rcl.Action` imports the generated `ActionMsgs`, `BuiltinInterfaces` and
  `UniqueIdentifierMsgs` modules. A standalone Pome of `action_msgs` (the `pomes` layout) would
  duplicate them.
- We accept that the client does not subscribe to `status`. `result` reports how a goal ended.
- We accept that results expire on the next event after `RESULT_TIMEOUT_MS`, not on a timer. An
  idle server keeps a finished goal in its latched status until the next request.

## Verification

- `test/action_test.emel` runs the server and client on TestRos: feedback and results, rejection,
  cancel by interrupt, by id and for all goals, late and waiting result requests, expiry, a failing
  `execute`, a duplicate goal id, and shutdown while a goal waits.
- `./action_smoke.sh` (after `./run.sh build`) runs the Fibonacci example on Events and WaitSet over
  Fast DDS against `ros2 action send_goal`, `ros2 action info`, rclcpp's action server and client
  (`test/action_peers`, built with colcon), and the latched `status` topic.
