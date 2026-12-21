#!/bin/bash
# Checks actions over Fast DDS (ROS_DOMAIN_ID, 57 by default, SHM): the Emela Fibonacci server and
# client on Events and WaitSet against `ros2 action`, rclcpp's action server and client
# (test/action_peers, built here with colcon) and each other. Run ./run.sh build first.
# Exits 1 when any check fails.
cd "$(dirname "$0")"
source /opt/ros/lyrical/setup.bash
export ROS_DOMAIN_ID=${ROS_DOMAIN_ID:-57} FASTDDS_BUILTIN_TRANSPORTS=SHM RMW_IMPLEMENTATION=rmw_fastrtps_cpp
M=target/emela/native/main
P=target/action_peers
fails=0
S=
trap '[ -n "$S" ] && kill $S 2>/dev/null' EXIT
check() { if eval "$2"; then echo "  ok   $1"; else echo "  FAIL $1"; fails=$((fails + 1)); fi; }
step() { echo "=== $*"; }

step "build the rclcpp peers"
colcon --log-base $P/log build --base-paths test/action_peers --build-base $P/build --install-base $P/install > $P.log 2>&1
check "rclcpp peers build" "[ -x $P/install/rclemel_action_peers/lib/rclemel_action_peers/fib_client ]"
CS=$P/install/rclemel_action_peers/lib/rclemel_action_peers/fib_server
CC=$P/install/rclemel_action_peers/lib/rclemel_action_peers/fib_client
source $P/install/setup.bash

for ex in events ws; do
  step "Emela server on $ex"
  $M fib_server $ex > s.log 2>&1 & S=$!
  sleep 1
  out=$(timeout 20 ros2 action send_goal --feedback /fibonacci example_interfaces/action/Fibonacci "{order: 5}" 2>&1)
  check "ros2 action send_goal: feedback and SUCCEEDED" "grep -q 'Goal finished with status: SUCCEEDED' <<< \"\$out\" && [ \$(grep -c '^Feedback' <<< \"\$out\") = 4 ]"
  out=$(timeout 20 ros2 action send_goal /fibonacci example_interfaces/action/Fibonacci "{order: 50}" 2>&1)
  check "ros2 action send_goal: order 50 rejected" "grep -q 'Goal was rejected' <<< \"\$out\""
  out=$(ros2 action info /fibonacci 2>&1)
  check "ros2 action info lists the server" "grep -q '/fibonacci_server' <<< \"\$out\""
  out=$(timeout 20 $CC 5 2>&1)
  check "rclcpp client: SUCCEEDED [0, 1, 1, 2, 3, 5]" "grep -q 'Result: SUCCEEDED \[0, 1, 1, 2, 3, 5\]' <<< \"\$out\""
  out=$(timeout 20 $CC 20 1200 2>&1)
  check "rclcpp client cancels: code 0, CANCELED" "grep -q 'Cancel response: code 0, goals canceling 1' <<< \"\$out\" && grep -q 'Result: CANCELED' <<< \"\$out\""
  out=$(timeout 20 $M fib_client $ex 4 2>&1)
  check "Emela client on $ex: result" "grep -q 'Result: \[0, 1, 1, 2, 3\]' <<< \"\$out\""
  timeout 20 $M fib_client $ex 20 1200 > /dev/null 2>&1
  sleep 1
  out=$(timeout 10 ros2 topic echo --once --qos-durability transient_local --qos-reliability reliable /fibonacci/_action/status action_msgs/msg/GoalStatusArray 2>&1)
  check "interrupted Emela client: the latched status is CANCELED" "grep -q 'status: 5' <<< \"\$out\""
  kill -INT $S; wait $S; s=$?
  check "Emela server exits 0 on SIGINT" "[ $s = 0 ]"

  step "rclcpp server, Emela client on $ex"
  $CS > cs.log 2>&1 & S=$!
  sleep 1
  out=$(timeout 20 $M fib_client $ex 5 2>&1); c=$?
  check "Emela client: four feedbacks and the result" "[ $c = 0 ] && [ \$(grep -c '^Feedback' <<< \"\$out\") = 4 ] && grep -q 'Result: \[0, 1, 1, 2, 3, 5\]' <<< \"\$out\""
  out=$(timeout 20 $M fib_client $ex 20 1000 2>&1)
  sleep 1
  check "interrupted Emela client: the rclcpp server cancels the goal" "grep -q 'canceled the goal' <<< \"\$out\" && grep -q 'goal canceled' cs.log"
  kill -INT $S; wait $S
done
echo "=== failures: $fails"
[ $fails = 0 ]
