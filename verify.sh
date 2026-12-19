#!/bin/bash
# What the candidate's verification ran (on the WSL machine, ROS 2 Lyrical, emela 0.29.1).
cd "$(dirname "$0")"
E=$HOME/.emela/bin/emela
step() { echo "=== $*"; }
step "emela check"; $E check; echo "exit $?"
step "emela test --target js (no ROS, no C)"; $E test --target js 2>&1 | tail -3
step "emela test --target native (no ROS headers or libraries)"; env -u EMELA_CC_ARGS $E test --target native 2>&1 | tail -3
step "native build with rcl"; ./run.sh build > build.log 2>&1; echo "exit $?"
grep -E "error|rcl_shim\.c" build.log | head -30
ls -la target/emela/native/main 2>&1
step "gcc -fsyntax-only -Wall -Wextra on the shim"
INC=""; for d in /opt/ros/lyrical/include/*/; do INC+=" -I$d"; done
gcc -std=c11 -fsyntax-only -Wall -Wextra $INC -Itarget/emela/native src/rcl_shim.c 2>&1 | head -40
echo "exit ${PIPESTATUS[0]}"
step "gcc -fsyntax-only -Wall -Wextra on the supervisor's process helper"
gcc -std=c11 -fsyntax-only -Wall -Wextra src/supervisor/proc.c 2>&1 | head -40
echo "exit ${PIPESTATUS[0]}"

step "smoke on ROS_DOMAIN_ID=${ROS_DOMAIN_ID:-57}: Events and WaitSet; SIGINT stops; exit codes are the program's"
if [ -x target/emela/native/main ]; then
  source /opt/ros/lyrical/setup.bash
  export ROS_DOMAIN_ID=${ROS_DOMAIN_ID:-57} FASTDDS_BUILTIN_TRANSPORTS=SHM
  M=target/emela/native/main
  T="timeout --preserve-status -s INT"
  for pair in "listener ticker" "listener_ws ticker_ws" "listener_ws ticker" "listener ticker_ws"; do
    set -- $pair
    $T 5 $M $1 > l.log 2>&1 & L=$!
    sleep 1
    $T 3 $M $2 > /dev/null 2>&1; t=$?
    wait $L; l=$?
    echo "$1 <- $2: publisher exit $t, listener exit $l, heard $(grep -c 'I heard' l.log): $(head -1 l.log)"
  done
  for srv in add_server add_server_ws; do
    $T 6 $M $srv > s.log 2>&1 & S=$!
    sleep 1
    out=$(timeout 5 $M add_client 2>&1); c=$?
    wait $S; s=$?
    echo "$srv: client exit $c ($out), server exit $s $(head -2 s.log)"
  done
  echo "client with no server (expect the 1 s Task.timeout):"
  timeout 8 $M add_client; echo "exit $?"
  echo "SIGINT while a client waits for a server that never comes (wait_for_service resolves with Shutdown):"
  $T 0.5 $M add_client_forever; echo "exit $?"
fi
