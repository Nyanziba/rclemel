#!/bin/bash
# Rcl.Layers on the rcl-linked binary: the config picks the base and the layers, the node code stays.
#   ./layers.sh            build, then run each case
#   ./layers.sh --no-build
cd "$(dirname "$0")"
[ "$1" = "--no-build" ] || { ./run.sh build > build.log 2>&1 || { tail -30 build.log; exit 1; }; }
source /opt/ros/lyrical/setup.bash
export ROS_DOMAIN_ID=${ROS_DOMAIN_ID:-57} FASTDDS_BUILTIN_TRANSPORTS=SHM
M=target/emela/native/main
T="timeout --preserve-status -s INT"
tmp=$(mktemp -d)
printf '{"executor": "waitset", "layers": [{"trace": {"tag": "ws"}}]}' > "$tmp/waitset.json"
printf '{"executor": "events", "layers": [{"record": {"path": "run.trace"}}]}' > "$tmp/unknown_layer.json"
printf '{"executor": "static"}' > "$tmp/unknown_executor.json"

echo "=== test base inside the real binary (TestRos arm of Layers.run)"
$M layered config/test.json echo > "$tmp/out" 2> "$tmp/err"; echo "exit $?"
cat "$tmp/out"; grep -E '\] (open|publish) ' "$tmp/err"

for bad in unknown_layer unknown_executor; do
  echo "=== $bad: fails before the context opens"
  $M layered "$tmp/$bad.json" listener; echo "exit $?"
done

echo "=== events: traced listener <- plain ticker"
$T 5 $M layered config/trace.json listener > "$tmp/out" 2> "$tmp/err" & L=$!
sleep 1
$T 3 $M ticker > /dev/null 2>&1
wait $L; echo "listener exit $?, heard $(grep -c 'I heard' "$tmp/out"), traced takes $(grep -c '\] take ' "$tmp/err")"
head -3 "$tmp/err"

echo "=== waitset: traced ticker -> plain listener"
$T 5 $M listener > "$tmp/out" 2>&1 & L=$!
sleep 1
$T 3 $M layered "$tmp/waitset.json" ticker > /dev/null 2> "$tmp/err"; t=$?
wait $L; echo "ticker exit $t, listener exit $?, heard $(grep -c 'I heard' "$tmp/out"), traced publishes $(grep -c '\] publish ' "$tmp/err")"
head -3 "$tmp/err"

echo "=== events: echo through a trace"
$M layered config/trace.json echo 2> "$tmp/err"; echo "exit $?, traced publishes $(grep -c '\] publish ' "$tmp/err")"
rm -rf "$tmp"
