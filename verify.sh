#!/bin/bash
# What the candidate's verification ran (on the WSL machine, ROS 2 Lyrical, emela 0.29.1).
# Exits 1 when any check fails (CI runs it).
cd "$(dirname "$0")"
E=$HOME/.emela/bin/emela
fails=0
step() { echo "=== $*"; }
check() { if eval "$2"; then echo "  ok   $1"; else echo "  FAIL $1"; fails=$((fails + 1)); fi; }
step "emela check"; $E check; c=$?; echo "exit $c"
check "emela check" "[ $c = 0 ]"
step "emela test --target js (no ROS, no C)"; $E test --target js > test.log 2>&1; c=$?; tail -3 test.log
check "js tests" "[ $c = 0 ]"
step "emela test --target native (no ROS headers or libraries)"; env -u EMELA_CC_ARGS $E test --target native > test.log 2>&1; c=$?; tail -3 test.log
check "native tests" "[ $c = 0 ]"
step "./run.sh test"; ./run.sh test > test.log 2>&1; c=$?; tail -3 test.log; echo "exit $c"
check "./run.sh test" "[ $c = 0 ]"
step "web build: the browser entry on Rosbridge (js)"; (cd web && $E build --target js > web.log 2>&1); c=$?; tail -3 web.log; echo "exit $c"
check "web build" "[ $c = 0 ]"
step "native build with rcl"; ./run.sh build > build.log 2>&1; c=$?; echo "exit $c"
grep -E "error|rcl_shim\.c" build.log | head -30
ls -la target/emela/native/main 2>&1
check "native build" "[ $c = 0 ] && [ -x target/emela/native/main ]"
step "gcc -fsyntax-only -Wall -Wextra on the shim and the C driver"
INC=""; for d in /opt/ros/lyrical/include/*/; do INC+=" -I$d"; done
gcc -std=c11 -fsyntax-only -Wall -Wextra $INC -Itarget/emela/native src/rcl_shim.c src/driven/rclemel_driven.c > gcc.log 2>&1; c=$?
head -40 gcc.log
echo "exit $c"
check "the shim and the C driver compile without warnings" "[ $c = 0 ] && [ ! -s gcc.log ]"

step "smoke on ROS_DOMAIN_ID=${ROS_DOMAIN_ID:-57}: Events and WaitSet; SIGINT stops; exit codes are the program's"
if [ -x target/emela/native/main ]; then
  source /opt/ros/lyrical/setup.bash
  export ROS_DOMAIN_ID=${ROS_DOMAIN_ID:-57} FASTDDS_BUILTIN_TRANSPORTS=SHM
  M=target/emela/native/main
  T="timeout --preserve-status -s INT"
  echo "names: rcl and Rcl.Names on the cases of Examples.NameCases"
  $M names_check 2>/dev/null; names=$?; echo "exit $names"
  check "rcl and Rcl.Names agree on every name case" "[ $names = 0 ]"
  echo "logs: --log-level emela_logs:=error keeps error and fatal only; /rosout carries them"
  $T 1.5 $M logs --ros-args --log-level emela_logs:=error > g.log 2>&1
  ge=$(grep -c 'error record' g.log); gf=$(grep -c 'fatal record' g.log)
  gw=$(grep -c 'warn record' g.log); gi=$(grep -c 'info record' g.log)
  echo "error $ge, fatal $gf, warn $gw, info $gi"
  check "--log-level emela_logs:=error keeps error and fatal only" "[ $ge -ge 1 ] && [ $gf -ge 1 ] && [ $gw = 0 ] && [ $gi = 0 ]"
  $T 12 $M logs > /dev/null 2>&1 & G=$!
  sleep 1
  rosout=$(timeout -s INT 8 ros2 topic echo --once --no-daemon /rosout rcl_interfaces/msg/Log 2>&1 | grep -E "^name:")
  echo "$rosout"
  kill -INT $G; wait $G
  check "/rosout carries the logs node's records" "grep -q 'name: emela_logs' <<< \"\$rosout\""
  for pair in "listener ticker" "listener_ws ticker_ws" "listener_ws ticker" "listener ticker_ws"; do
    set -- $pair
    $T 5 $M $1 > l.log 2>&1 & L=$!
    sleep 1
    $T 3 $M $2 > /dev/null 2>&1; t=$?
    wait $L; l=$?
    heard=$(grep -c 'I heard' l.log)
    echo "$1 <- $2: publisher exit $t, listener exit $l, heard $heard: $(head -1 l.log)"
    check "$1 hears $2 and both exit 0 on SIGINT" "[ $t = 0 ] && [ $l = 0 ] && [ $heard -ge 1 ]"
  done
  for srv in add_server add_server_ws; do
    $T 6 $M $srv > s.log 2>&1 & S=$!
    sleep 1
    out=$(timeout 5 $M add_client 2>&1); c=$?
    wait $S; s=$?
    echo "$srv: client exit $c ($out), server exit $s $(head -2 s.log)"
    check "$srv answers add_client" "[ $c = 0 ] && [ $s = 0 ] && grep -q 'Result of add_two_ints: 5' <<< \"\$out\""
  done
  echo "client with no server (expect the 1 s Task.timeout):"
  out=$(timeout 8 $M add_client 2>&1); c=$?; echo "$out"; echo "exit $c"
  check "add_client times out with no server" "[ $c = 0 ] && grep -q 'did not answer in time' <<< \"\$out\""
  echo "SIGINT while a client waits for a server that never comes (wait_for_service resolves with Shutdown):"
  out=$($T 0.5 $M add_client_forever 2>&1); c=$?; echo "$out"; echo "exit $c"
  check "SIGINT ends wait_for_service" "[ $c = 0 ] && grep -q 'shut down while waiting' <<< \"\$out\""
fi
echo "=== failures: $fails"
[ "$fails" = 0 ]
