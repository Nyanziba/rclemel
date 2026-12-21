#!/bin/bash
# Load on the wake protocol over real Fast DDS (stress modes of src/examples/stress.emel).
#   ./stress.sh [rounds]      after ./run.sh build; M=path/to/main to run another build (TSan)
#   ONLY=regex ./stress.sh    only the scenarios whose title matches
# Each round SIGINTs a process mid-stream at a random time and expects exit 0 within 10 s; a process
# still alive then is reported as a hang with its threads' kernel wait channels, and killed. The
# subscriber process also runs a 10 ms timer: fewer than half the ticks its lifetime allows is
# reported as starved (a stalled executor that SIGINT later unblocks still exits 0). The lost wake-up
# scenarios run each client to its end instead and expect its call A to be answered.
cd "$(dirname "$0")" || exit 1
source /opt/ros/lyrical/setup.bash
export ROS_DOMAIN_ID=${ROS_DOMAIN_ID:-57} FASTDDS_BUILTIN_TRANSPORTS=SHM
M=${M:-target/emela/native/main}
ROUNDS=${1:-10}
fails=0

# stop NAME PID: SIGINT, then await_exit.
stop() {
  kill -INT "$2" 2>/dev/null
  await_exit "$1" "$2"
}

# await_exit NAME PID: wait up to 10 s. Prints the verdict; returns the exit code.
await_exit() {
  local name=$1 pid=$2
  for _ in $(seq 100); do
    kill -0 "$pid" 2>/dev/null || break
    sleep 0.1
  done
  if kill -0 "$pid" 2>/dev/null; then
    echo "  HANG $name (pid $pid), thread wait channels:"
    for t in /proc/"$pid"/task/*; do echo "    $(cat "$t"/comm) $(cat "$t"/wchan)"; done
    kill -KILL "$pid"
    wait "$pid" 2>/dev/null
    fails=$((fails + 1))
    return 137
  fi
  wait "$pid"
  local code=$?
  [ "$code" = 0 ] || { echo "  FAIL $name exit $code"; fails=$((fails + 1)); }
  return "$code"
}

# starved NAME LOG MS: the `ticks N` of the log's last line against MS milliseconds of a 10 ms timer.
starved() {
  local ticks
  ticks=$(tail -1 "$2" | sed -n 's/.*ticks \([0-9]*\).*/\1/p')
  [ -n "$ticks" ] || return 0
  echo "  $1: $ticks ticks in $3 ms ($((ticks * 1000 / ($3 / 10 + 1)))/1000 of the period count)"
  if [ $((ticks * 2)) -lt $(($3 / 10)) ]; then
    echo "  STARVED $1"
    fails=$((fails + 1))
  fi
}

# Milliseconds of CLOCK_BOOTTIME: the wall clock of WSL steps by hundreds of ms when it resyncs.
now_ms() { awk '{ printf "%d", $1 * 1000 }' /proc/uptime; }

# rand_sleep MIN_DS MAX_DS: sleep a random number of tenths of a second in [MIN, MAX].
rand_sleep() { sleep "$(awk -v a="$1" -v b="$2" -v r="$RANDOM" 'BEGIN { printf "%.1f", (a + r % (b - a + 1)) / 10 }')"; }

scenario() {
  local title=$1 server=$2 load=$3
  [[ $title =~ ${ONLY:-.} ]] || return 0
  echo "=== $title ($ROUNDS rounds)"
  for i in $(seq "$ROUNDS"); do
    $M $server > srv.log 2>&1 & S=$!
    sleep 0.5
    t0=$(now_ms)
    $M $load > load.log 2>&1 & L=$!
    rand_sleep 10 30
    stop "$load" "$L"; l=$?
    starved "$load" load.log $(($(now_ms) - t0))
    if [ "$i" -eq "$ROUNDS" ]; then rand_sleep 0 3; fi
    stop "$server" "$S"; s=$?
    echo "  round $i: load exit $l [$(tail -1 load.log)] server exit $s [$(tail -1 srv.log)]"
  done
}

# Both processes interrupted at the same instant, mid-stream.
together() {
  local title=$1 a=$2 b=$3
  [[ $title =~ ${ONLY:-.} ]] || return 0
  echo "=== $title ($ROUNDS rounds)"
  for i in $(seq "$ROUNDS"); do
    t0=$(now_ms)
    $M $a > a.log 2>&1 & A=$!
    $M $b > b.log 2>&1 & B=$!
    rand_sleep 5 25
    kill -INT "$A" "$B" 2>/dev/null
    await_exit "$a" "$A"; x=$?
    await_exit "$b" "$B"; y=$?
    starved "$b" b.log $(($(now_ms) - t0))
    echo "  round $i: exit $x [$(tail -1 a.log)] / exit $y [$(tail -1 b.log)]"
  done
}

# One server for all rounds; each round runs the load to its end and wants "A answered".
lost() {
  local title=$1 server=$2 load=$3
  [[ $title =~ ${ONLY:-.} ]] || return 0
  echo "=== $title ($ROUNDS rounds)"
  $M $server > srv.log 2>&1 & S=$!
  for i in $(seq "$ROUNDS"); do
    $M $load > load.log 2>&1 & L=$!
    await_exit "$load" "$L"; l=$?
    tail -1 load.log | grep -q "A answered" || { echo "  LOST WAKE-UP $load"; fails=$((fails + 1)); }
    echo "  round $i: load exit $l [$(tail -1 load.log)]"
  done
  stop "$server" "$S"; s=$?
  echo "  server exit $s [$(tail -1 srv.log)]"
}

scenario "Events subscribers: 1 ms cancels, reopen per round, SIGINT mid-stream" "stress_pub" "stress_sub"
scenario "WaitSet subscribers under an Events flood" "stress_pub" "stress_sub ws"
scenario "Events subscriber draining a flood beside a 10 ms timer" "stress_pub" "stress_drain"
scenario "WaitSet subscriber draining a flood beside a 10 ms timer" "stress_pub" "stress_drain ws"
scenario "Events client: 8 callers, 1 ms cancels, SIGINT mid-call" "add_server" "stress_call"
scenario "WaitSet client against a WaitSet server" "add_server_ws" "stress_call ws"
lost "Events client: the call a response wakes is interrupted before it runs" "stress_slow_adds" "stress_lost_wakeup"
lost "WaitSet client: the call a response wakes is interrupted before it runs" "stress_slow_adds ws" "stress_lost_wakeup ws"
together "SIGINT to publisher and subscribers at once (Events)" "stress_pub" "stress_sub"
rm -f srv.log load.log a.log b.log
echo "=== failures: $fails"
[ "$fails" = 0 ]
