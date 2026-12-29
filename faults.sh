#!/bin/bash
# The shim's error paths against the real rcl, by LD_PRELOAD fault injection (tools/fault_inject.c).
#   ./faults.sh      after ./run.sh build; M=path/to/main to run another build
# A failed rcl_wait must end every wait on the wait set promptly with its text, and a failure at the
# end of rclem_context_start must release what it acquired, in reverse order. Under an RMW whose
# on-new-data setters return RCL_RET_UNSUPPORTED, Events must serve those entities from the wait
# thread and finalize it at the end.
cd "$(dirname "$0")" || exit 1
source /opt/ros/lyrical/setup.bash
export ROS_DOMAIN_ID=${ROS_DOMAIN_ID:-57} FASTDDS_BUILTIN_TRANSPORTS=SHM
M=${M:-target/emela/native/main}
SO=/tmp/rclem_fault_inject.so
INC=""
for d in /opt/ros/lyrical/include/*/; do INC+=" -I$d"; done
# shellcheck disable=SC2086
gcc -std=c11 -Wall -Wextra -shared -fPIC -O2 -o "$SO" tools/fault_inject.c $INC \
  -L/opt/ros/lyrical/lib -Wl,-rpath,/opt/ros/lyrical/lib -lrcutils -ldl || exit 1
fails=0

# run FAULT ARGS...: runs main with the fault for at most 10 s (then SIGINT); sets out, code, ms.
run() {
  local t0
  t0=$(date +%s%N)
  out=$(FAULT=$1 LD_PRELOAD=$SO timeout -s INT 10 $M "${@:2}" 2>&1)
  code=$?
  ms=$((($(date +%s%N) - t0) / 1000000))
}

# in_order GOT WANT: the words of WANT appear in GOT in that order (rcl may log its own calls too).
in_order() {
  awk -v got="$1" -v want="$2" 'BEGIN {
    n = split(got, g, " "); m = split(want, w, " "); j = 1
    for (i = 1; i <= n && j <= m; i++) if (g[i] == w[j]) j++
    exit !(j > m)
  }'
}

# check NAME CONDITION: prints the verdict.
check() {
  if eval "$2"; then echo "  ok   $1"; else echo "  FAIL $1"; fails=$((fails + 1)); fi
}

echo "=== rcl_wait fails: the parked waits end with its text (no 10 s SIGINT, no spinning)"
for spec in "rcl_wait:0 listener_ws" "rcl_wait:1 listener_ws"; do
  # shellcheck disable=SC2086
  run $spec
  echo "  $spec: exit $code in $ms ms: $(echo "$out" | grep -v '^fault:' | tail -1)"
  check "$spec ends within 5 s" "[ $ms -lt 5000 ]"
  check "$spec reports the rcl_wait error" "grep -q 'rcl_wait: injected rcl_wait failure' <<< \"\$out\""
done
timeout -s INT 12 $M add_server > /dev/null 2>&1 &
S=$!
sleep 1
run rcl_wait:1 stress_call ws
kill -INT $S 2>/dev/null
wait $S
echo "  rcl_wait:1 stress_call ws (8 calls parked on the wait set): exit $code in $ms ms: $(echo "$out" | grep -v '^fault:' | tail -1)"
check "the client ends within 5 s" "[ $ms -lt 5000 ]"
check "the client reports the rcl_wait error" "grep -q 'rcl_wait: injected rcl_wait failure' <<< \"\$out\""

echo "=== the signal relay's pipe fails: rclem_context_start releases what it acquired"
for ex in listener listener_ws; do
  run signal_pipe $ex
  got=$(echo "$out" | sed -n 's/^fault: //p' | paste -sd ' ')
  echo "  $ex: exit $code: $(echo "$out" | grep -v '^fault:' | tail -1)"
  echo "    released: $got"
  want="rcl_clock_fini rcl_shutdown rcl_context_fini rcl_init_options_fini"
  [ $ex = listener_ws ] && want="rcl_wait_set_fini rcl_guard_condition_fini $want"
  check "$ex fails with the pipe error" "[ $code != 0 ] && grep -q 'pipe: ' <<< \"\$out\""
  check "$ex releases, in order: $want" "in_order \"\$got\" \"$want\""
done
echo "=== the on-new-data setters are unsupported: Events falls back to the wait thread"
# interrupt SECS ARGS...: runs ARGS, SIGINTs it after SECS s, waits at most 10 s more (then KILL,
# code 137); sets out and code.
interrupt() {
  local secs=$1 p
  shift
  "$@" > fallback.log 2>&1 &
  p=$!
  sleep "$secs"
  kill -INT $p
  for _ in $(seq 100); do kill -0 $p 2>/dev/null || break; sleep 0.1; done
  kill -0 $p 2>/dev/null && kill -KILL $p
  wait $p
  code=$?
  out=$(cat fallback.log)
}
F="env FAULT=unsupported LD_PRELOAD=$SO"
$M talker > /dev/null 2>&1 &
P=$!
interrupt 4 $F $M listener
kill -INT $P
wait $P
got=$(echo "$out" | sed -n 's/^fault: //p' | paste -sd ' ')
echo "  listener: exit $code, heard $(grep -c 'I heard' <<< "$out")"
echo "    calls: $got"
check "listener's subscription setter is refused" "grep -q 'unsupported rcl_subscription_set_on_new_message_callback' <<< \"\$out\""
check "the wait thread waits (rcl_wait)" "in_order \"\$got\" 'rcl_wait'"
check "listener hears the talker and exits 0 on SIGINT" "[ $code = 0 ] && grep -q 'I heard' <<< \"\$out\""
want="rcl_wait_set_fini rcl_guard_condition_fini rcl_clock_fini rcl_shutdown rcl_context_fini"
check "listener finalizes the wait thread: $want" "in_order \"\$got\" \"$want\""
$F $M add_server > server.log 2>&1 &
S=$!
sleep 1
out=$($F timeout 10 $M add_client 2>&1)
code=$?
kill -INT $S
wait $S
s=$?
echo "  add_client: exit $code: $(grep -v '^fault:' <<< "$out" | tail -1); add_server: exit $s"
check "the client's and the service's setters are refused" "grep -q 'unsupported rcl_client_set_on_new_response_callback' <<< \"\$out\" && grep -q 'unsupported rcl_service_set_on_new_request_callback' server.log"
check "the call is answered on the wait thread" "[ $code = 0 ] && [ $s = 0 ] && grep -q 'Result of add_two_ints: 5' <<< \"\$out\""
$M stress_pub > /dev/null 2>&1 &
P=$!
sleep 0.5
interrupt 3 $F $M stress_sub
kill -INT $P
wait $P
echo "  stress_sub: exit $code: $(grep -v '^fault:' <<< "$out" | tail -1)"
check "4 subscribers reopening per round with 1 ms cancels exit 0 having taken messages" "[ $code = 0 ] && grep -q 'taken [1-9]' <<< \"\$out\""
rm -f fallback.log server.log
echo "=== failures: $fails"
[ "$fails" = 0 ]
