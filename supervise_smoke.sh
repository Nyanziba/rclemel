#!/bin/bash
# `main supervise` end to end against real processes and the ros2 CLI. Needs `./run.sh build`.
# Uses ROS_DOMAIN_ID (75 unless set) and its own temp dir; exits non-zero if any check fails.
cd "$(dirname "$0")"
source /opt/ros/lyrical/setup.bash
export ROS_DOMAIN_ID=${ROS_DOMAIN_ID:-75} FASTDDS_BUILTIN_TRANSPORTS=SHM
M=$PWD/target/emela/native/main
[ -x "$M" ] || { echo "no $M: run ./run.sh build first"; exit 2; }
D=$(mktemp -d /tmp/supervise_smoke.XXXXXX)
CRASHER=crasher_$$
SLEEP=1000.$$
LEFTOVER="sleep 100[0-3]\.$$"
STOP_TIMEOUT_S=2
FAILS=0
PIDS=()

check() {
  if eval "$2"; then echo "PASS $1"; else echo "FAIL $1"; FAILS=$((FAILS + 1)); fi
}

# Writes the /supervisor/status JSON to $D/status.json; false if the service did not answer.
status() {
  timeout 20 ros2 service call /supervisor/status std_srvs/srv/Trigger > "$D/call.out" 2>&1 || return 1
  python3 - "$D/call.out" "$D/status.json" <<'PY'
import ast, re, sys
m = re.search(r"message=('.*')\)\s*$", open(sys.argv[1]).read(), re.S)
if not m:
    sys.exit(1)
open(sys.argv[2], "w").write(ast.literal_eval(m.group(1)))
PY
}

# field <node> <key>: one field of a node in the last status; "null" for none.
field() {
  python3 -c '
import json, sys
n = next(n for n in json.load(open(sys.argv[1]))["nodes"] if n["name"] == sys.argv[2])
v = n[sys.argv[3]]
print("null" if v is None else v)' "$D/status.json" "$1" "$2"
}

# wait_until <seconds> <condition on the status>: polls the status until the condition holds.
wait_until() {
  local end=$((SECONDS + $1))
  while [ $SECONDS -lt $end ]; do
    if status && eval "$2"; then return 0; fi
    sleep 0.5
  done
  return 1
}

call() { timeout 20 ros2 service call "/supervisor/$1" std_srvs/srv/Trigger > "$D/cmd.out" 2>&1; }

events() { grep "\"node\":\"$1\"" "$D/logs/events.jsonl" 2>/dev/null; }

# boom_tails <node>: how many of its events have a tail line that is exactly "boom".
boom_tails() {
  events "$1" | python3 -c '
import json, sys
print(sum("boom" in json.loads(l)["tail"].split("\n") for l in sys.stdin if json.loads(l)["tail"]))'
}

alive() { kill -0 "$1" 2>/dev/null; }

cat > "$D/config.json" <<EOF
{
  "log_dir": "$D/logs",
  "nodes": [
    { "name": "ticker", "cmd": ["$M", "ticker"], "respawn": "on_failure", "stop_timeout_ms": ${STOP_TIMEOUT_S}000 },
    { "name": "crasher", "cmd": ["sh", "-c", "printf 'b%sm\\\\n' oo >&2; sleep 0.3; exit 3", "$CRASHER"],
      "respawn": "on_failure", "respawn_delay_ms": 200, "respawn_max_retries": 2, "stop_timeout_ms": ${STOP_TIMEOUT_S}000 },
    { "name": "clean", "cmd": ["sh", "-c", "exit 0"], "respawn": "on_failure", "stop_timeout_ms": ${STOP_TIMEOUT_S}000 },
    { "name": "sleeper", "cmd": ["sleep", "$SLEEP"], "autostart": false, "stop_timeout_ms": ${STOP_TIMEOUT_S}000 },
    { "name": "tree", "cmd": ["sh", "-c", "sleep 1001.$$ & exec sleep 1002.$$"], "stop_timeout_ms": ${STOP_TIMEOUT_S}000 },
    { "name": "stubborn", "cmd": ["sh", "-c", "trap '' INT; exec sleep 1003.$$"], "stop_timeout_ms": 500 }
  ]
}
EOF

"$M" supervise "$D/config.json" > "$D/supervisor.out" 2>&1 &
S=$!

check "status answers" 'wait_until 30 true'
check "crasher ends failed after 3 starts and 2 retries" \
  'wait_until 15 "[ \"\$(field crasher state)\" = failed ]" && [ "$(field crasher starts)" = 3 ] && [ "$(field crasher retries)" = 2 ]'
check "events.jsonl has 3 crasher exits with code 3 and a boom line in the tail" \
  '[ "$(events crasher | grep -c "\"reason\":\"exit code 3\"")" = 3 ] && [ "$(boom_tails crasher)" = 3 ]'
check "clean ends stopped after 1 start" '[ "$(field clean state)" = stopped ] && [ "$(field clean starts)" = 1 ]'

call sleeper/start
check "sleeper start runs a live pid" 'wait_until 10 "[ \"\$(field sleeper state)\" = running ]" && alive "$(field sleeper pid)"'
OLD=$(field sleeper pid); PIDS+=("$OLD")
call sleeper/restart
check "sleeper restart gives a new pid and the old one is gone" \
  'wait_until 10 "[ \"\$(field sleeper state)\" = running ] && [ \"\$(field sleeper pid)\" != $OLD ]" && ! alive "$OLD"'
NEW=$(field sleeper pid); PIDS+=("$NEW")
call sleeper/stop
check "sleeper stop stops it and its pid is gone" 'wait_until 10 "[ \"\$(field sleeper state)\" = stopped ]" && ! alive "$NEW"'
call sleeper/start
check "sleeper starts again and runs into the shutdown" 'wait_until 10 "[ \"\$(field sleeper state)\" = running ]"'
PIDS+=("$(field sleeper pid)")
check "tree and stubborn run" 'status && [ "$(field tree state)" = running ] && [ "$(field stubborn state)" = running ]'
PIDS+=("$(field tree pid)" "$(field stubborn pid)")

check "ticker runs" 'status && [ "$(field ticker state)" = running ]'
TICKER=$(field ticker pid); PIDS+=("$TICKER")
check "a child inherits the ROS environment: /chatter is heard" \
  'timeout 15 ros2 topic echo --once --no-daemon /chatter std_msgs/msg/String 2>/dev/null | grep -q "Hello World"'
kill -KILL "$TICKER"
check "SIGKILLed ticker is respawned with a new pid" \
  'wait_until 15 "[ \"\$(field ticker state)\" = running ] && [ \"\$(field ticker pid)\" != $TICKER ]"'
PIDS+=("$(field ticker pid)")
check "the event says killed by signal 9" 'events ticker | grep -q "\"signal\":9"'

START=$SECONDS
kill -INT $S
sleep 0.2
kill -INT $S
LIMIT=$((STOP_TIMEOUT_S * 2 + 1))
for _ in $(seq $((LIMIT * 10))); do alive $S || break; sleep 0.1; done
if alive $S; then kill -KILL $S; fi
wait $S; CODE=$?
check "SIGINT twice: the supervisor still drains and exits 0 within ${LIMIT}s (exit $CODE after $((SECONDS - START))s)" '[ "$CODE" = 0 ] && [ $((SECONDS - START)) -le $LIMIT ]'
none_alive() {
  for p in "${PIDS[@]}"; do alive "$p" && return 1; done
  ! pgrep -f "$CRASHER" > /dev/null && ! pgrep -f "$LEFTOVER" > /dev/null
}
check "no child is left, grandchildren included (pids ${PIDS[*]})" none_alive
check "events.jsonl has stubborn's exit from the shutdown, by SIGTERM after the ignored SIGINT" \
  'events stubborn | grep "\"failure\":false" | grep -q "\"signal\":15"'

if [ $FAILS -gt 0 ]; then
  echo "--- supervisor output"; cat "$D/supervisor.out"
  echo "--- events.jsonl"; cat "$D/logs/events.jsonl" 2>/dev/null
  echo "--- last status"; cat "$D/status.json" 2>/dev/null; echo
  echo "$FAILS check(s) failed; files in $D"
  exit 1
fi
echo "all checks passed"
rm -rf "$D"
