#!/bin/bash
#   ./timing.sh              build, then check that a timed listener publishes stats ros2 can read
#   ./timing.sh --no-build
#   ./timing.sh --bench [n]  n runs each (default 5) of the bench node, alternating no layer and timing;
#                            run it alone: ~/bin/rclemel-exclusive ./timing.sh --bench
#   ROS_DOMAIN_ID defaults to 79 (57 is the LT demo).
cd "$(dirname "$0")"
source /opt/ros/lyrical/setup.bash
export ROS_DOMAIN_ID=${ROS_DOMAIN_ID:-79} FASTDDS_BUILTIN_TRANSPORTS=SHM
M=target/emela/native/main
T="timeout --preserve-status -s INT"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
printf '{"executor": "events"}' > "$tmp/plain.json"

if [ "$1" = "--bench" ]; then
  for i in $(seq "${2:-5}"); do
    for c in plain config/timing.json; do
      [ "$c" = plain ] && c="$tmp/plain.json"
      printf '%-8s ' "$(basename "$c" .json)"
      $M layered "$c" bench || exit 1
    done
  done
  exit 0
fi

[ "$1" = "--no-build" ] || { ./run.sh build > build.log 2>&1 || { tail -30 build.log; exit 1; }; }
failed=0
# ros2 topic echo takes several seconds to start on a busy machine, so it starts first.
timeout 45 ros2 topic echo --no-daemon --once /rclemel/timing diagnostic_msgs/msg/DiagnosticArray > "$tmp/echo" 2>&1 & E=$!
sleep 15
$T 25 $M layered config/timing.json listener > "$tmp/out" 2>&1 &
sleep 1
$T 23 $M ticker > /dev/null 2>&1 &
wait $E
wait
cat "$tmp/echo"
grep -q "name: listener/chatter" "$tmp/echo" && grep -q "key: mean_ns" "$tmp/echo" \
  && echo "ok   ros2 decodes the stats of listener/chatter" || { echo "FAIL no stats for listener/chatter"; failed=1; }
exit $failed
