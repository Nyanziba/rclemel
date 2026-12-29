#!/bin/bash
# Smoke test of lifecycle nodes (src/lifecycle.emel) against a real ROS graph. Run ./run.sh build
# first. ROS_DOMAIN_ID defaults to 76.
#   ./lifecycle_smoke.sh               all checks
#   ONLY=cli ./lifecycle_smoke.sh      one of: table, cli, ws
# table: the state machine of `main lifecycle_talker` equals rcl_lifecycle's, as served by an rclpy
#        LifecycleNode: available states, transition graph, and the transitions from each state.
# cli:   `ros2 lifecycle nodes/get/set/list` drive the talker; its LifecyclePublisher sends only while
#        active; a request that is not valid now is refused; transition events are published.
# ws:    the same talker on the WaitSet executor answers `ros2 lifecycle`.
cd "$(dirname "$0")"
source /opt/ros/lyrical/setup.bash
export ROS_DOMAIN_ID=${ROS_DOMAIN_ID:-76} FASTDDS_BUILTIN_TRANSPORTS=SHM
M=target/emela/native/main
LOG=${LOG:-/tmp/rclemel-lifecycle-smoke-$ROS_DOMAIN_ID}
mkdir -p "$LOG"
failed=0
check() { if eval "$2"; then echo "ok   $1"; else echo "FAIL $1"; failed=1; fi; }
want() { [ -z "$ONLY" ] || [ "$ONLY" = "$1" ]; }
lc() { timeout 30 ros2 lifecycle "$@" --no-daemon 2>&1; }
trap 'kill $(jobs -p) 2>/dev/null' EXIT

# An rclpy LifecycleNode: its state machine is rcl_lifecycle's.
reference() {
  python3 -c '
import rclpy
from rclpy.executors import ExternalShutdownException
from rclpy.lifecycle import LifecycleNode
rclpy.init()
try:
    rclpy.spin(LifecycleNode("rcl_lifecycle_ref"))
except (KeyboardInterrupt, ExternalShutdownException):
    pass
'
}

# Prints a node's available states, transition graph and current transitions, one per line.
machine() {
  python3 - "$1" <<'EOF'
import sys
import rclpy
from lifecycle_msgs.srv import GetAvailableStates, GetAvailableTransitions, GetState
rclpy.init()
node = rclpy.create_node('rclemel_lifecycle_probe')
def call(srv, name):
    c = node.create_client(srv, f'{sys.argv[1]}/{name}')
    assert c.wait_for_service(timeout_sec=10), name
    f = c.call_async(srv.Request())
    rclpy.spin_until_future_complete(node, f, timeout_sec=10)
    return f.result()
s = call(GetState, 'get_state').current_state
print(f'state {s.id} {s.label}')
for s in call(GetAvailableStates, 'get_available_states').available_states:
    print(f'available state {s.id} {s.label}')
for name in ('get_transition_graph', 'get_available_transitions'):
    for d in call(GetAvailableTransitions, name).available_transitions:
        t = d.transition
        print(f'{name} {t.id} {t.label} {d.start_state.id} {d.start_state.label} -> {d.goal_state.id} {d.goal_state.label}')
EOF
}

if want table; then
  echo "=== table: lc_talker against rcl_lifecycle (rclpy) on ROS_DOMAIN_ID=$ROS_DOMAIN_ID"
  reference > "$LOG/ref" 2>&1 & R=$!
  $M lifecycle_talker > "$LOG/talker_table" 2>&1 & T=$!
  sleep 2
  for node in rcl_lifecycle_ref lc_talker; do
    timeout 15 ros2 service call /$node/change_state lifecycle_msgs/srv/ChangeState '{transition: {id: 1, label: activate}}' 2>&1 | grep -o 'success=[A-Za-z]*' > "$LOG/mixed_$node"
  done
  check "id 1 with label activate: answered as rcl_lifecycle does ($(cat "$LOG/mixed_rcl_lifecycle_ref"))" \
    "[ -s $LOG/mixed_rcl_lifecycle_ref ] && diff $LOG/mixed_rcl_lifecycle_ref $LOG/mixed_lc_talker > /dev/null"
  for pair in "start 1 unconfigured" "configure 2 inactive" "activate 3 active" "deactivate 2 inactive" "cleanup 1 unconfigured" "shutdown 4 finalized"; do
    set -- $pair; step=$1; expect="state $2 $3"
    if [ $step != start ]; then
      lc set /rcl_lifecycle_ref $step > /dev/null
      lc set /lc_talker $step > /dev/null
    fi
    machine /rcl_lifecycle_ref > "$LOG/ref_$step" 2>&1
    machine /lc_talker > "$LOG/ours_$step" 2>&1
    check "after $step: $expect, the same states and transitions as rcl_lifecycle ($(wc -l < "$LOG/ours_$step") lines)" \
      "[ \"\$(head -1 $LOG/ref_$step)\" = '$expect' ] && grep -q '^get_transition_graph' $LOG/ref_$step && diff $LOG/ref_$step $LOG/ours_$step > $LOG/diff_$step"
  done
  kill -INT $T $R; wait $T; t=$?
  check "the talker ends with exit 0 on SIGINT (got $t)" "[ $t = 0 ]"
fi

if want cli; then
  echo "=== cli: ros2 lifecycle against main lifecycle_talker"
  $M lifecycle_talker > "$LOG/talker" 2>&1 & T=$!
  sleep 2
  check "nodes lists /lc_talker" "lc nodes | grep -qx /lc_talker"
  check "get: unconfigured [1]" "[ \"\$(lc get /lc_talker)\" = 'unconfigured [1]' ]"
  check "list from unconfigured: configure [1] and shutdown [5]" \
    "lc list /lc_talker > $LOG/list1; grep -q '^- configure \[1\]' $LOG/list1 && grep -q '^- shutdown \[5\]' $LOG/list1 && [ \$(grep -c '^- ' $LOG/list1) = 2 ]"
  out=$(timeout 15 ros2 service call /lc_talker/change_state lifecycle_msgs/srv/ChangeState '{transition: {id: 3}}' 2>&1)
  check "change_state activate from unconfigured is refused" "echo \"\$out\" | grep -q 'success=False'"
  check "the CLI does not offer activate from unconfigured" "lc set /lc_talker activate | grep -q 'Unknown transition requested'"
  timeout 20 ros2 topic echo /lc_talker/transition_event lifecycle_msgs/msg/TransitionEvent --once --no-daemon > "$LOG/event" 2>&1 & V=$!
  sleep 3
  check "set configure: Transitioning successful" "lc set /lc_talker configure | grep -q 'Transitioning successful'"
  wait $V
  check "a transition event: configure, unconfigured -> configuring" \
    "grep -q 'label: configure' $LOG/event && grep -A2 'start_state' $LOG/event | grep -q unconfigured && grep -A2 'goal_state' $LOG/event | grep -q configuring"
  check "get: inactive [2]" "[ \"\$(lc get /lc_talker)\" = 'inactive [2]' ]"
  timeout 4 ros2 topic echo /lifecycle_chatter std_msgs/msg/String --no-daemon > "$LOG/inactive" 2>&1
  check "inactive: nothing on lifecycle_chatter in 4 s" "! grep -qiE 'Lifecycle HelloWorld|error|exception' $LOG/inactive"
  check "set activate: Transitioning successful" "lc set /lc_talker activate | grep -q 'Transitioning successful'"
  check "get: active [3]" "[ \"\$(lc get /lc_talker)\" = 'active [3]' ]"
  timeout 5 ros2 topic echo /lifecycle_chatter std_msgs/msg/String --no-daemon > "$LOG/active" 2>&1
  check "active: lifecycle_chatter carries messages ($(grep -c 'Lifecycle HelloWorld' "$LOG/active") in 5 s)" \
    "grep -q 'Lifecycle HelloWorld' $LOG/active"
  check "set deactivate: Transitioning successful" "lc set /lc_talker deactivate | grep -q 'Transitioning successful'"
  timeout 4 ros2 topic echo /lifecycle_chatter std_msgs/msg/String --no-daemon > "$LOG/deactivated" 2>&1
  check "deactivated: nothing on lifecycle_chatter in 4 s" "! grep -qiE 'Lifecycle HelloWorld|error|exception' $LOG/deactivated"
  check "set shutdown: Transitioning successful" "lc set /lc_talker shutdown | grep -q 'Transitioning successful'"
  check "get: finalized [4]" "[ \"\$(lc get /lc_talker)\" = 'finalized [4]' ]"
  kill -INT $T; wait $T; t=$?
  check "the talker ends with exit 0 on SIGINT (got $t)" "[ $t = 0 ]"
  check "the talker ran each step: $(grep '^on ' "$LOG/talker" | tr '\n' ' ')" \
    "[ \"\$(grep '^on ' $LOG/talker | tr '\n' ' ')\" = 'on Configuring on Activating on Deactivating on ShuttingDown(from: Inactive) ' ]"
fi

if want ws; then
  echo "=== ws: main lifecycle_talker_ws (WaitSet executor)"
  $M lifecycle_talker_ws > "$LOG/talker_ws" 2>&1 & T=$!
  sleep 2
  check "get: unconfigured [1]" "[ \"\$(lc get /lc_talker)\" = 'unconfigured [1]' ]"
  check "set configure, set activate: Transitioning successful" \
    "lc set /lc_talker configure | grep -q 'Transitioning successful' && lc set /lc_talker activate | grep -q 'Transitioning successful'"
  timeout 5 ros2 topic echo /lifecycle_chatter std_msgs/msg/String --no-daemon > "$LOG/active_ws" 2>&1
  check "active: lifecycle_chatter carries messages" "grep -q 'Lifecycle HelloWorld' $LOG/active_ws"
  kill -INT $T; wait $T; t=$?
  check "the talker ends with exit 0 on SIGINT (got $t)" "[ $t = 0 ]"
fi

[ $failed = 0 ] && echo "lifecycle smoke: all checks passed" || echo "lifecycle smoke: FAILED (logs in $LOG)"
exit $failed
