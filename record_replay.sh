#!/bin/bash
#   ./record_replay.sh            build, record nodes on ROS 2, replay them on TestRos; exits 1 if any expectation fails
#   ./record_replay.sh --no-build
cd "$(dirname "$0")"
[ "$1" = "--no-build" ] || { ./run.sh build > build.log 2>&1 || { tail -30 build.log; exit 1; }; }
source /opt/ros/lyrical/setup.bash
export ROS_DOMAIN_ID=${ROS_DOMAIN_ID:-57} FASTDDS_BUILTIN_TRANSPORTS=SHM
M=$PWD/target/emela/native/main
T="timeout --preserve-status -s INT"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"; kill $(jobs -p) 2>/dev/null' EXIT
failed=0
expect() {
  if [ "$2" = "$3" ]; then echo "ok   $1: $2"; else echo "FAIL $1: got $2, want $3"; failed=1; fi
}
cd "$tmp"
printf '{"executor": "events", "layers": [{"record": {"path": "fusion.rec"}}]}' > record_fusion.json
printf '{"executor": "test", "layers": [{"replay": {"path": "fusion.rec"}}]}' > replay_fusion.json
printf '{"executor": "test", "layers": [{"replay": {"path": "tampered.rec"}}]}' > replay_tampered.json
printf '{"executor": "waitset", "layers": [{"record": {"path": "listener.rec"}}]}' > record_listener.json
printf '{"executor": "test", "layers": [{"replay": {"path": "listener.rec"}}]}' > replay_listener.json
printf '{"executor": "events", "layers": [{"replay": {"path": "fusion.rec"}}]}' > replay_on_events.json
P="ros2 topic pub --no-daemon"

echo "=== events: record fusion while the left range drops from 500 to 100"
$T 16 $M layered record_fusion.json fusion > /dev/null 2> record.err & F=$!
sleep 1
$T 14 $P -r 10 /range/right std_msgs/msg/Int32 "{data: 300}" > /dev/null 2>&1 & R=$!
sleep 3
$T 5 $P -r 7 /range/left std_msgs/msg/Int32 "{data: 500}" > /dev/null 2>&1
$T 5 $P -r 7 /range/left std_msgs/msg/Int32 "{data: 100}" > /dev/null 2>&1
wait $R
wait $F
expect "record exit" "$?" 0
echo "     record lines: $(grep -c '"take"' fusion.rec) takes, $(grep -c '"fire"' fusion.rec) fires"
outputs=$(grep -c '"publish"' fusion.rec)
nearest=$(grep -o '"publish":{"cdr":"[^"]*"' fusion.rec | sort -u | wc -l)
[ "$outputs" -ge 10 ] && echo "ok   recorded $outputs publishes" || { echo "FAIL recorded $outputs publishes"; failed=1; }
expect "distinct nearest readings (300, then 100)" "$nearest" 2

echo "=== test: replay fusion without ROS traffic"
$M layered replay_fusion.json fusion > /dev/null 2> replay.err
expect "replay exit" "$?" 0
expect "replay report" "$(grep -c '^\[replay\] [0-9]* events matched' replay.err)" 1

echo "=== test: a changed output is reported at its line"
line=$(grep -m1 '"publish"' fusion.rec)
n=$(echo "$line" | grep -o '"n":[0-9]*' | cut -d: -f2)
python3 -c 'import re, sys
for l in open("fusion.rec"):
    if l.rstrip("\n") == sys.argv[1]:
        l = re.sub(r"\"cdr\":\"[^\"]*\"", "\"cdr\":\"AAEAAOgDAAA=\"", l)
    sys.stdout.write(l)' "$line" > tampered.rec
$M layered replay_tampered.json fusion > /dev/null 2> tampered.err
expect "tampered exit" "$?" 1
expect "first divergence" "$(grep -o '^\[replay\] diverged at line [0-9]*' tampered.err)" "[replay] diverged at line $n"
expect "typed error" "$(grep -o 'ReplayDiverged' tampered.err | head -1)" "ReplayDiverged"

echo "=== waitset: record listener <- ticker, replay it, same lines heard"
$T 6 $M layered record_listener.json listener > recorded.out 2> /dev/null & L=$!
sleep 1
$T 4 $M ticker > /dev/null 2>&1
wait $L
expect "record exit" "$?" 0
$M layered replay_listener.json listener > replayed.out 2> replay_listener.err
expect "replay exit" "$?" 0
heard=$(grep -c 'I heard' recorded.out)
[ "$heard" -ge 5 ] && echo "ok   heard $heard while recording" || { echo "FAIL heard $heard while recording"; failed=1; }
expect "replayed lines equal recorded lines" "$(cmp -s recorded.out replayed.out && echo same || echo different)" same

echo "=== replay needs the test executor"
$M layered replay_on_events.json fusion 2> misplaced.err
expect "exit" "$?" 1
expect "error" "$(grep -o 'MisplacedReplay' misplaced.err | head -1)" MisplacedReplay

exit $failed
