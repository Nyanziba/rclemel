#!/bin/bash
#   ./layers.sh            build, then run each case; exits 1 if any expectation fails
#   ./layers.sh --no-build
cd "$(dirname "$0")"
[ "$1" = "--no-build" ] || { ./run.sh build > build.log 2>&1 || { tail -30 build.log; exit 1; }; }
source /opt/ros/lyrical/setup.bash
export ROS_DOMAIN_ID=${ROS_DOMAIN_ID:-57} FASTDDS_BUILTIN_TRANSPORTS=SHM
M=target/emela/native/main
T="timeout --preserve-status -s INT"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
failed=0
expect() {
  if [ "$2" = "$3" ]; then echo "ok   $1: $2"; else echo "FAIL $1: got $2, want $3"; failed=1; fi
}
printf '{"executor": "waitset", "layers": [{"trace": {"tag": "ws"}}]}' > "$tmp/waitset.json"
printf '{"executor": "events", "layers": [{"record": {"path": "run.trace"}}]}' > "$tmp/unknown_layer.json"
printf '{"executor": "static"}' > "$tmp/unknown_executor.json"
printf '{"executor": "events", "layers": [{"trace": {"tga": "x"}}]}' > "$tmp/unknown_field.json"

echo "=== test base inside the real binary (TestRos arm of Layers.run)"
$M layered config/test.json echo > "$tmp/out" 2> "$tmp/err"
expect "exit" "$?" 0
expect "heard" "$(grep -c '^heard echo' "$tmp/out")" 3
expect "publish lines, outer then inner" "$(grep '\] publish ' "$tmp/err" | cut -d']' -f1 | tr -d '[' | tr '\n' ' ')" "outer inner outer inner outer inner "

for pair in unknown_layer:UnknownLayer unknown_executor:UnknownExecutor unknown_field:UnknownField; do
  bad=${pair%%:*} want=${pair##*:}
  echo "=== $bad: fails before the context opens"
  $M layered "$tmp/$bad.json" listener 2> "$tmp/err"
  expect "exit" "$?" 1
  expect "error" "$(grep -oE 'Unknown(Layer|Executor|Field)' "$tmp/err" | head -1)" "$want"
done

echo "=== events: traced listener <- plain ticker"
$T 5 $M layered config/trace.json listener > "$tmp/out" 2> "$tmp/err" & L=$!
sleep 1
$T 3 $M ticker > /dev/null 2>&1
wait $L
expect "listener exit" "$?" 0
heard=$(grep -c 'I heard' "$tmp/out")
expect "traced takes equal messages heard" "$(grep -c '\] take ' "$tmp/err")" "$heard"
[ "$heard" -ge 4 ] || { echo "FAIL heard only $heard"; failed=1; }

echo "=== waitset: traced ticker -> plain listener"
$T 5 $M listener > "$tmp/out" 2>&1 & L=$!
sleep 1
$T 3 $M layered "$tmp/waitset.json" ticker > /dev/null 2> "$tmp/err"
expect "ticker exit" "$?" 0
wait $L
expect "listener exit" "$?" 0
published=$(grep -c '\] publish ' "$tmp/err")
heard=$(grep -c 'I heard' "$tmp/out")
[ "$published" -ge 4 ] && [ "$heard" -ge 4 ] && echo "ok   traced publishes $published, heard $heard" || { echo "FAIL traced publishes $published, heard $heard"; failed=1; }

# Seed 14 gives the first arrivals on chatter the fates kept, dropped, duplicated, kept, kept,
# duplicated, with delays up to 1.5 s against a 0.5 s period: the heard numbers step by 2 0 1 1 1 0
# in both runs. The fourth arrival (delay 293 ms) waits behind the third (1056 ms).
# A plain listener beside it times the ticker: message n left at the earliest of (heard - 500 n ms).
# Each message's delay from then is from 0 to 1.5 s, never more.
stamp() { while IFS= read -r line; do echo "$(date +%s%3N) $line"; done; }
for run in 1 2; do
  echo "=== events: listener under faults <- plain ticker (run $run)"
  stdbuf -oL $T 9 $M layered config/faults.json listener 2> "$tmp/err" | stamp > "$tmp/out" & L=$!
  stdbuf -oL $T 9 $M listener 2> /dev/null | stamp > "$tmp/plain" & P=$!
  sleep 1
  $T 7 $M ticker > /dev/null 2>&1
  wait $L
  expect "listener exit" "$?" 0
  wait $P
  heard() { grep -oE '^[0-9]+ I heard: \[Hello World: [0-9]+' "$1" | awk '{print $1, $6}'; }
  steps=$(heard "$tmp/out" | awk 'NR > 1 {printf "%d ", $2 - prev} {prev = $2}')
  echo "     steps: $steps"
  expect "first steps between heard numbers" "$(echo "$steps" | cut -d' ' -f1-6)" "2 0 1 1 1 0"
  echo "$steps" | grep -q -- '-' && { echo "FAIL a heard number went down: $steps"; failed=1; }
  delays=$(awk 'NR == FNR {t = $1 - 500 * $2; if (NR == 1 || t < base) base = t; next} {printf "%d ", $1 - base - 500 * $2}' <(heard "$tmp/plain") <(heard "$tmp/out"))
  echo "     delays (ms): $delays"
  echo "$delays" | awk '{for (i = 1; i <= NF; i++) {if ($i > 1600 || $i < -50) bad = 1; if ($i > 500) long = 1}} END {exit !(long && !bad)}' \
    && echo "ok   delays within 0 to 1.5 s, some over 0.5 s" || { echo "FAIL delays: $delays"; failed=1; }
done

echo "=== events: echo through a trace"
$M layered config/trace.json echo > "$tmp/out" 2> "$tmp/err"
expect "exit" "$?" 0
expect "heard" "$(grep -c '^heard echo' "$tmp/out")" 3
expect "traced publishes" "$(grep -c '\] publish ' "$tmp/err")" 3

exit $failed
