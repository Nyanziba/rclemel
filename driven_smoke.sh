#!/bin/bash
# Smoke test of C-driven mode (docs/design/c-driven.md) against a real ROS graph. Run ./run.sh build
# first. Needs demo_nodes_cpp and turtlesim. ROS_DOMAIN_ID defaults to 59; SECONDS_TURTLE to 20.
#   ./driven_smoke.sh            all checks
#   ONLY=echo ./driven_smoke.sh  one of: lint, cli, echo, turtle
cd "$(dirname "$0")"
source /opt/ros/lyrical/setup.bash
export ROS_DOMAIN_ID=${ROS_DOMAIN_ID:-59} FASTDDS_BUILTIN_TRANSPORTS=SHM QT_QPA_PLATFORM=offscreen
M=target/emela/native/main
D=src/driven/rclemel_driven.c
LOG=${LOG:-/tmp/rclemel-driven-smoke}
mkdir -p "$LOG"
failed=0
checks=0
check() { checks=$((checks + 1)); if eval "$2"; then echo "ok   $1"; else echo "FAIL $1"; failed=1; fi; }
want() { [ -z "$ONLY" ] || [ "$ONLY" = "$1" ]; }
stop() { kill -INT "$@" 2>/dev/null; }
quiet() { ! grep -v '^rclemel: driven node ' "$1" | grep -q '^rclemel: '; }
trap 'kill $(jobs -p) 2>/dev/null' EXIT

if want lint; then
  echo "=== exports run on the loop thread only (structure of $D)"
  check "no rmw callback is registered" "! grep -q 'set_on_new' $D"
  check "one thread besides the loop: the signal waiter" \
    "[ \$(grep -c 'pthread_create(' $D) = 1 ] && grep -q 'pthread_create(&d->signal_thread, NULL, rcld_signal_main' $D"
  check "the signal waiter calls no export" \
    "! sed -n '/^static void \*rcld_signal_main/,/^}/p' $D | grep -qE 'rcld_call|table_of|->call'"
  check "exports are called at two sites, each right after rcld_enter" \
    "! grep -q -- '->call(' $D && [ \$(grep -cE '\\b(f|table_of)\\(' $D) = 2 ] && grep -B1 'em_bytes reply = f(cdr, len)' $D | grep -q rcld_enter && grep -B1 'table_of(argv\[0\])' $D | grep -q rcld_enter"
fi

if want cli; then
  echo "=== the command line"
  $M driven > "$LOG/cli1" 2>&1; c=$?
  check "main driven: exit 2 and usage (got $c)" "[ $c = 2 ] && grep -q 'usage: main driven' $LOG/cli1"
  $M driven nosuch > "$LOG/cli2" 2>&1; c=$?
  check "main driven nosuch: exit 2 (got $c)" "[ $c = 2 ] && grep -q 'no driven node named .nosuch.' $LOG/cli2"
  $M > "$LOG/cli3" 2>&1
  check "main with no command reaches the Emela main" "grep -q 'usage: main talker' $LOG/cli3"
fi

if want echo; then
  echo "=== echo: demo talker -> main driven echo -> demo listener on chatter_upper"
  ros2 run demo_nodes_cpp listener --ros-args -r chatter:=chatter_upper > "$LOG/listener" 2>&1 &
  L=$!
  $M driven echo > "$LOG/echo" 2>&1 &
  E=$!
  sleep 2
  ros2 run demo_nodes_cpp talker > "$LOG/talker" 2>&1 &
  T=$!
  sleep 8
  stop $T
  sleep 1
  stop $E
  wait $E; e=$?
  stop $L
  wait $T $L 2>/dev/null
  sent=$(grep -c 'Publishing' "$LOG/talker")
  heard=$(grep -c 'I heard: \[HELLO WORLD: [0-9]*\]' "$LOG/listener")
  echo "     talker sent $sent, listener heard $heard in capitals: $(grep -m1 'I heard' "$LOG/listener")"
  check "the listener heard the talker in capitals" "[ $heard -ge 5 ] && [ $heard -ge \$(( $sent - 2 )) ]"
  check "echo exits 0 on SIGINT (got $e)" "[ $e = 0 ]"
  check "echo printed nothing but its start line" "quiet $LOG/echo"
fi

if want turtle; then
  echo "=== turtle: turtlesim <- main driven turtle for ${SECONDS_TURTLE:-20} s"
  ros2 run turtlesim turtlesim_node > "$LOG/turtlesim" 2>&1 &
  S=$!
  sleep 3
  python3 - "${SECONDS_TURTLE:-20}" > "$LOG/watch" 2>&1 <<'PY' &
import json, math, sys, time
import rclpy
from geometry_msgs.msg import Twist
from turtlesim_msgs.msg import Pose
rclpy.init()
n = rclpy.create_node("driven_smoke_watch")
s = {"cmd": 0, "turning": 0, "pose": 0, "min_x": 99.0, "max_x": -1.0, "min_y": 99.0, "max_y": -1.0, "path": 0.0}
last = []
def on_cmd(t):
    s["cmd"] += 1
    s["turning"] += t.angular.z != 0.0
def on_pose(p):
    s["pose"] += 1
    for k, v in (("x", p.x), ("y", p.y)):
        s["min_" + k] = min(s["min_" + k], v)
        s["max_" + k] = max(s["max_" + k], v)
    if last:
        s["path"] += math.hypot(p.x - last[0], p.y - last[1])
    last[:] = [p.x, p.y]
n.create_subscription(Twist, "/turtle1/cmd_vel", on_cmd, 10)
n.create_subscription(Pose, "/turtle1/pose", on_pose, 10)
end = time.monotonic() + float(sys.argv[1])
while time.monotonic() < end:
    rclpy.spin_once(n, timeout_sec=0.1)
print(json.dumps(s))
PY
  W=$!
  sleep 1
  $M driven turtle > "$LOG/turtle" 2>&1 &
  U=$!
  wait $W
  stop $U
  wait $U; u=$?
  stop $S
  wait $S 2>/dev/null
  w=$(tail -1 "$LOG/watch")
  echo "     $w"
  field() { python3 -c "import json,sys; print(json.loads(sys.argv[1])['$1'])" "$w" 2>/dev/null || echo 0; }
  cmd=$(field cmd); turning=$(field turning); path=$(field path); poses=$(field pose)
  min_x=$(field min_x); max_x=$(field max_x); min_y=$(field min_y); max_y=$(field max_y)
  secs=${SECONDS_TURTLE:-20}
  check "commands flow at about 10 Hz ($cmd in ${secs} s)" "[ $cmd -ge \$(( (secs - 3) * 9 )) ]"
  check "some commands turn ($turning)" "[ $turning -ge 1 ]"
  check "the turtle moved ($path)" "python3 -c 'import sys; sys.exit(not $path > 10)'"
  check "no wall hit in the turtlesim log" "! grep -qi 'hit the wall' $LOG/turtlesim"
  check "stayed off the walls ($poses poses, x $min_x..$max_x, y $min_y..$max_y)" \
    "[ $poses -gt 0 ] && python3 -c 'import sys; sys.exit(not (min($min_x, $min_y) > 0.2 and max($max_x, $max_y) < 10.9))'"
  check "turtle exits 0 on SIGINT (got $u)" "[ $u = 0 ]"
  check "turtle printed nothing but its start line" "quiet $LOG/turtle"
fi

if [ $checks = 0 ]; then
  echo "no checks ran: ONLY=$ONLY is not one of lint, cli, echo, turtle"
  exit 2
fi
[ $failed = 0 ] && echo "all $checks passed" || echo "some checks failed (logs in $LOG)"
exit $failed
