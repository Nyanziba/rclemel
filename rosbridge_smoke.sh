#!/bin/bash
# The browser build of the nodes (web/) against native nodes, through a real rosbridge_server:
# Node 22 runs web/target/emela/js/main.mjs as the page would. Needs rosbridge_server
# (ros-lyrical-rosbridge-server); ROSBRIDGE_SETUP names a script that makes it available, for an
# install outside /opt/ros. Uses ROS_DOMAIN_ID (57 by default) and ROSBRIDGE_PORT (9090).
cd "$(dirname "$0")"
source /opt/ros/lyrical/setup.bash
[ -n "$ROSBRIDGE_SETUP" ] && source "$ROSBRIDGE_SETUP"
export ROS_DOMAIN_ID=${ROS_DOMAIN_ID:-57} FASTDDS_BUILTIN_TRANSPORTS=SHM
PORT=${ROSBRIDGE_PORT:-9090}
URL=ws://127.0.0.1:$PORT
M=target/emela/native/main
W="node web/run.mjs"
T="timeout --preserve-status -s INT"
fails=0
expect() { if grep -q "$2" "$3"; then echo "ok   $1"; else echo "FAIL $1"; sed 's/^/     /' "$3" | head -20; fails=$((fails + 1)); fi; }

echo "=== build"
./run.sh build > build.log 2>&1 || { echo "native build failed"; tail -20 build.log; exit 1; }
(cd web && ~/.emela/bin/emela build --target js > ../web_build.log 2>&1) || { echo "web build failed"; tail -20 web_build.log; exit 1; }

echo "=== rosbridge on $URL, ROS_DOMAIN_ID=$ROS_DOMAIN_ID"
ros2 run rosbridge_server rosbridge_websocket --ros-args -p port:=$PORT -p address:=127.0.0.1 > rosbridge.log 2>&1 &
RB=$!
trap 'kill -INT $RB 2>/dev/null; wait $RB 2>/dev/null' EXIT
for _ in $(seq 50); do (exec 3<>/dev/tcp/127.0.0.1/$PORT) 2>/dev/null && break; sleep 0.2; done

echo "=== nodes"
$W listener $URL --for 6000 > web_listener.log 2>&1 & L=$!
sleep 1.5
$T 4 $M talker > /dev/null 2>&1
wait $L
expect "native talker -> web listener" "I heard: \[Hello World: " web_listener.log
expect "web listener ends on shutdown" "\[listener\] ended" web_listener.log

$T 8 $M listener > native_listener.log 2>&1 & L=$!
sleep 1.5
$W talker $URL > web_talker.log 2>&1
wait $L
expect "web talker -> native listener" "I heard: \[Hello World: " native_listener.log
expect "web talker ends after ten" "\[talker\] ended" web_talker.log

$T 6 $M add_server > /dev/null 2>&1 & S=$!
sleep 1.5
$W add_client $URL 2 3 > web_client.log 2>&1
wait $S
expect "web client -> native add_two_ints server" "Result of add_two_ints: 5" web_client.log

$W add_server $URL --for 6000 > web_server.log 2>&1 & S=$!
sleep 1.5
timeout 5 $M add_client > native_client.log 2>&1
wait $S
expect "native client -> web add_two_ints server" "Result of add_two_ints: 5" native_client.log

$W listener ws://127.0.0.1:1 > web_refused.log 2>&1
expect "no rosbridge: the node fails with RclError" "\[listener\] RclError: cannot connect" web_refused.log

echo "=== $fails failed"
exit $((fails > 0))
