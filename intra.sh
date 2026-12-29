#!/bin/bash
# Rcl.Intra against the real rcl, on both executors: `main intra` alone, then beside a listener in
# another process. Every message its subscriptions take must come as the value (its message type
# fails to decode), and the publishes that reach rcl are counted with LD_PRELOAD (tools/fault_inject.c).
#   ./intra.sh      after ./run.sh build; M=path/to/main to run another build
cd "$(dirname "$0")" || exit 1
source /opt/ros/lyrical/setup.bash
export ROS_DOMAIN_ID=${ROS_DOMAIN_ID:-57} FASTDDS_BUILTIN_TRANSPORTS=SHM
M=${M:-target/emela/native/main}
SO=/tmp/rclem_fault_inject_$ROS_DOMAIN_ID.so
INC=""
for d in /opt/ros/lyrical/include/*/; do INC+=" -I$d"; done
# shellcheck disable=SC2086
gcc -std=c11 -Wall -Wextra -shared -fPIC -O2 -o "$SO" tools/fault_inject.c $INC \
  -L/opt/ros/lyrical/lib -Wl,-rpath,/opt/ros/lyrical/lib -lrcutils -ldl || exit 1
fails=0

check() {
  if eval "$2"; then echo "  ok   $1"; else echo "  FAIL $1"; fails=$((fails + 1)); fi
}

# probe EXECUTOR WAIT_MS: runs `main intra`; sets out, code, published.
probe() {
  out=$(LD_PRELOAD=$SO timeout -s INT 20 $M intra "$1" "$2" 2>&1)
  code=$?
  published=$(grep -c '^fault: rcl_publish_serialized_message' <<< "$out")
  grep -v '^fault:' <<< "$out" | sed 's/^/    /'
}

expect_probe() {
  check "$1: exits 0" "[ $code = 0 ]"
  check "$1: 50 taken in order, without CDR" "grep -q 'stream: 50 taken, in order: True' <<< \"\$out\""
  check "$1: keep_last(2) keeps the newest two" "grep -q 'keep_last(2): 49 50 -' <<< \"\$out\""
  check "$1: a late transient-local subscription gets the last 3" \
    "grep -q 'transient_local(3), late: a3 a4 a5 -' <<< \"\$out\""
}

for ex in events ws; do
  echo "=== $ex, alone: only the transient-local publisher reaches rcl"
  probe $ex 0
  expect_probe "$ex alone"
  check "$ex alone: rcl got 5 publishes (the transient-local ones), got $published" "[ $published = 5 ]"

  echo "=== $ex, beside a listener in another process: rcl gets every publish, once"
  timeout -s INT 25 $M listener --ros-args -r chatter:=intra_probe > /tmp/ip_listener_$ROS_DOMAIN_ID.log 2>&1 &
  L=$!
  probe $ex 2000
  sleep 1
  kill -INT $L 2>/dev/null
  wait $L
  heard=$(grep -c 'I heard' /tmp/ip_listener_$ROS_DOMAIN_ID.log)
  missed=$(comm -23 <( (seq 1 50; printf 'a%s\n' 1 2 3 4 5) | sort) \
    <(sed -n 's/^I heard: \[\(.*\)\]$/\1/p' /tmp/ip_listener_$ROS_DOMAIN_ID.log | sort) | paste -sd ' ')
  [ -n "$missed" ] && echo "    the listener missed: $missed"
  expect_probe "$ex beside a listener"
  check "$ex beside a listener: rcl got 55 publishes, got $published" "[ $published = 55 ]"
  check "$ex beside a listener: the listener heard 55, heard $heard" "[ $heard = 55 ]"
done
echo "=== failures: $fails"
[ "$fails" = 0 ]
