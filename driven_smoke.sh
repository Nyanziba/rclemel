#!/bin/bash
# Smoke test of C-driven mode (docs/design/c-driven.md) against a real ROS graph. Run ./run.sh build
# first. Needs demo_nodes_cpp. ROS_DOMAIN_ID defaults to 59.
#   ./driven_smoke.sh            all checks
#   ONLY=echo ./driven_smoke.sh  one of: lint, cli, echo
cd "$(dirname "$0")"
source /opt/ros/lyrical/setup.bash
export ROS_DOMAIN_ID=${ROS_DOMAIN_ID:-59} FASTDDS_BUILTIN_TRANSPORTS=SHM
M=target/emela/native/main
D=src/driven/rclemel_driven.c
LOG=${LOG:-/tmp/rclemel-driven-smoke}
mkdir -p "$LOG"
failed=0
check() { if eval "$2"; then echo "ok   $1"; else echo "FAIL $1"; failed=1; fi; }
want() { [ -z "$ONLY" ] || [ "$ONLY" = "$1" ]; }
stop() { kill -INT "$@" 2>/dev/null; }

if want lint; then
  echo "=== exports run on the loop thread only (structure of $D)"
  check "no rmw callback is registered" "! grep -q 'set_on_new' $D"
  check "one thread besides the loop: the signal waiter" \
    "[ \$(grep -c 'pthread_create(' $D) = 1 ] && grep -q 'pthread_create(&d->signal_thread, NULL, rcld_signal_main' $D"
  check "the signal waiter calls no export" \
    "! sed -n '/^static void \*rcld_signal_main/,/^}/p' $D | grep -qE 'rcld_call|table_of|->call'"
  check "both export call sites are guarded by rcld_enter" \
    "[ \$(grep -c 'rcld_enter(' $D) = 3 ] && grep -B1 'em_bytes reply = f(cdr, len)' $D | grep -q rcld_enter && grep -B1 'table_of(argv\[0\])' $D | grep -q rcld_enter"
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
  check "echo printed no error" "! grep -qE 'rclemel: .*(error|cannot|malformed|no publisher)' $LOG/echo"
fi

[ $failed = 0 ] && echo "all passed" || echo "some checks failed (logs in $LOG)"
exit $failed
