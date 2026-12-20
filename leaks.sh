#!/bin/bash
# Leaks over open/close cycles and at shutdown, over real Fast DDS.
#   ./leaks.sh                 after ./run.sh build; M=path/to/main to run another build
#   A=path/to/main ./leaks.sh  also runs an ASan build under LeakSanitizer
#                              (EMELA_CC_EXTRA="-fsanitize=address -g" ./run.sh build)
#   VALGRIND=path ./leaks.sh   also runs M under memcheck (VALGRIND_DEBUG: its --extra-debuginfo-path)
#   SECS=40 ./leaks.sh         length of the growth runs; ONLY=regex runs the matching sections
# The cycling modes: stress_sub reopens 4 subscriptions every round, stress_reopen a node with a
# service, a client and a timer, stress_call abandons calls at 1 ms (also with no server, so that
# no response ever comes for them). Each runs on Events, WaitSet and Events with the setters
# refused (FAULT=unsupported: the wait-thread fallback), then gets SIGINT.
# 1. EMELA_LEAK_CHECK: each run exits 0, not 99 (Emela objects still live at exit).
# 2. Growth: from the lowest VmRSS of the middle third of the run to that of the last third, less
#    than GROW_KB_PER_MIN (slots and calls that never return to the free lists stay reachable, so
#    the exit-time checks cannot see them; the lowest sample rides out heap churn).
# 3. LeakSanitizer and memcheck: no leak at exit.
cd "$(dirname "$0")" || exit 1
source /opt/ros/lyrical/setup.bash
export ROS_DOMAIN_ID=${ROS_DOMAIN_ID:-57} FASTDDS_BUILTIN_TRANSPORTS=SHM EMELA_LEAK_CHECK=1
M=${M:-target/emela/native/main}
SECS=${SECS:-40}
GROW_KB_PER_MIN=${GROW_KB_PER_MIN:-4096}
[ "$SECS" -ge 15 ] || { echo "SECS must be at least 15"; exit 1; }
LOG=$(mktemp -d)
SO=$LOG/fault_inject.so
INC=""
for d in /opt/ros/lyrical/include/*/; do INC+=" -I$d"; done
# shellcheck disable=SC2086
gcc -std=c11 -Wall -Wextra -shared -fPIC -O2 -o "$SO" tools/fault_inject.c $INC \
  -L/opt/ros/lyrical/lib -Wl,-rpath,/opt/ros/lyrical/lib -lrcutils -ldl || exit 1
fails=0

check() {
  if eval "$2"; then echo "  ok   $1"; else echo "  FAIL $1"; fails=$((fails + 1)); fi
}

# interrupt SECS SAMPLE ARGS...: runs ARGS, SIGINTs it after SECS s and waits at most grace s more
# (30 by default; then KILL, code 137). With SAMPLE=1 records VmRSS each 5 s in rss. Sets out and code.
interrupt() {
  local secs=$1 sample=$2 p
  shift 2
  "$@" > "$LOG/run" 2>&1 &
  p=$!
  rss=()
  if [ "$sample" = 1 ]; then
    for _ in $(seq $((secs / 5))); do
      sleep 5
      rss+=("$(awk '/VmRSS/ { print $2 }' /proc/$p/status 2>/dev/null || echo 0)")
    done
  else
    sleep "$secs"
  fi
  local t=$SECONDS
  kill -INT $p
  for _ in $(seq $((${grace:-30} * 10))); do kill -0 $p 2>/dev/null || break; sleep 0.1; done
  kill -0 $p 2>/dev/null && kill -KILL $p
  wait $p
  code=$?
  stop_s=$((SECONDS - t))
  out=$(grep -v '^fault:' "$LOG/run")
  refused=$(grep -c '^fault: unsupported' "$LOG/run")
}

# fallback_check LABEL FAULTENV: with the fault, the setters were refused.
fallback_check() {
  [ -n "$2" ] && check "$1: the setters were refused" "[ $refused -gt 0 ]"
  return 0
}

# with_peer PEER: starts the process the cycling mode talks to (stress_pub or add_server).
with_peer() {
  $M "$1" > /dev/null 2>&1 &
  peer=$!
  sleep 1
}
end_peer() {
  kill -INT "$peer"
  wait "$peer"
}

# cycles RUN: for each cycling mode and readiness, RUN LABEL ARGS... (ARGS without the binary).
cycles() {
  local run=$1 mode label ex
  for mode in stress_sub stress_reopen stress_call "stress_call alone"; do
    label=$mode
    peer=
    case $mode in
      stress_sub) with_peer stress_pub ;;
      stress_call) with_peer add_server ;;
      "stress_call alone") mode=stress_call label="stress_call, no server" ;;
    esac
    for ex in events ws fallback; do
      case $ex in
        events) $run "$label" "" $mode ;;
        ws) $run "$label ws" "" $mode ws ;;
        fallback) $run "$label (fallback)" "FAULT=unsupported" $mode ;;
      esac
    done
    [ -n "$peer" ] && end_peer
  done
}

section() { [[ $1 =~ ${ONLY:-.} ]] && echo "=== $1"; }

# growth LABEL FAULTENV ARGS...
growth() {
  local label=$1 fault=$2 pre=""
  shift 2
  [ -n "$fault" ] && pre="LD_PRELOAD=$SO"
  interrupt "$SECS" 1 env $fault $pre "$M" "$@"
  local n=${#rss[@]} warm last rate
  warm=$(printf '%s\n' "${rss[@]:$((n / 3)):$((2 * n / 3 - n / 3))}" | sort -n | head -1)
  last=$(printf '%s\n' "${rss[@]:$((2 * n / 3))}" | sort -n | head -1)
  rate=$(((last - warm) * 60 / ((2 * n / 3 - n / 3) * 5)))
  echo "  $label: exit $code, VmRSS kB every 5 s: ${rss[*]} [$(tail -1 <<< "$out")]"
  fallback_check "$label" "$fault"
  check "$label cycled until SIGINT ($n of $((SECS / 5)) samples)" \
    "[ $n = $((SECS / 5)) ] && ! printf '%s\n' \"\${rss[@]}\" | grep -qx 0"
  check "$label exits 0 (not 99: no Emela object live at exit)" "[ $code = 0 ]"
  check "$label grows $rate kB/min from the middle to the last third (< $GROW_KB_PER_MIN)" \
    "[ $rate -lt $GROW_KB_PER_MIN ]"
}

# lsan LABEL FAULTENV ARGS...: the ASan build, cycling for 10 s.
lsan() {
  local label=$1 fault=$2 pre=""
  shift 2
  [ -n "$fault" ] && pre="LD_PRELOAD=$(gcc -print-file-name=libasan.so):$SO"
  interrupt 10 0 env ASAN_OPTIONS=detect_leaks=1 $fault $pre "$A" "$@"
  echo "  $label: exit $code [$(grep -v '^  ' <<< "$out" | grep -m1 -E 'SUMMARY|^[a-z]+:')]"
  fallback_check "$label" "$fault"
  check "$label: no sanitizer report, exit 0" "[ $code = 0 ] && ! grep -q 'ERROR: .*Sanitizer' <<< \"\$out\""
  [ $code = 0 ] || grep -A14 -m3 -E 'Direct leak|ERROR: Address' <<< "$out" | head -60
}

# memcheck LABEL FAULTENV ARGS...: the plain build under valgrind, 30 s (it runs ~30x slower, and
# its shutdown and leak scan take minutes).
memcheck() {
  local label=$1 fault=$2 pre="" grace=300
  shift 2
  [ -n "$fault" ] && pre="LD_PRELOAD=$SO"
  interrupt 30 0 env $fault $pre "$VALGRIND" -q --leak-check=full --errors-for-leak-kinds=definite \
    --error-exitcode=42 --suppressions=tools/valgrind.supp \
    ${VALGRIND_DEBUG:+"--extra-debuginfo-path=$VALGRIND_DEBUG"} "$M" "$@"
  echo "  $label: exit $code ${stop_s} s after SIGINT [$(grep -v '^==' <<< "$out" | tail -1)]"
  fallback_check "$label" "$fault"
  check "$label: no definite leak, exit 0" "[ $code = 0 ]"
  [ $code = 0 ] || grep -A14 -m3 'definitely lost' <<< "$out" | head -60
}

if section "shutdown: EMELA_LEAK_CHECK on the examples, interrupted"; then
  for ex in listener listener_ws add_server add_server_ws ticker ticker_ws fusion turtle_ros add_client_forever; do
    interrupt 2 0 "$M" $ex
    check "$ex exits 0 on SIGINT (not 99)" "[ $code = 0 ]"
  done
fi
section "open/close cycles: VmRSS for $SECS s, EMELA_LEAK_CHECK" && cycles growth
[ -n "$A" ] && section "open/close cycles under LeakSanitizer ($A)" && cycles lsan
[ -n "$VALGRIND" ] && section "open/close cycles under memcheck" && cycles memcheck
rm -rf "$LOG"
echo "=== failures: $fails"
[ "$fails" = 0 ]
