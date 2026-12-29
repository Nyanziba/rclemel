#!/bin/bash
# Compares the graph queries with the ros2 CLI on a graph of C++ nodes (demo_nodes_cpp talker,
# listener and add_two_ints_server), on both executors, and checks that the graph wait wakes when a
# C++ node comes and goes. Needs a native build (./run.sh build). Prints OK or the differences.
#   ROS_DOMAIN_ID=67 tools/graph_check.sh
cd "$(dirname "$0")/.."
source /opt/ros/lyrical/setup.bash
export ROS_DOMAIN_ID=${ROS_DOMAIN_ID:?set ROS_DOMAIN_ID} FASTDDS_BUILTIN_TRANSPORTS=SHM
M=target/emela/native/main
OUT=$(mktemp -d)
fails=0
pids=()
cleanup() { kill -INT "${pids[@]}" 2>/dev/null; wait 2>/dev/null; }
trap cleanup EXIT

# A fresh ros2 CLI process may answer before its own discovery has seen the nodes: ask again.
cli() {
  local out=$1 want=$2; shift 2
  for _ in 1 2 3 4 5; do "$@" --no-daemon > "$out" 2>&1; grep -q -- "$want" "$out" && return; sleep 1; done
}

check() { if [ "$2" = 0 ]; then echo "ok   $1"; else echo "FAIL $1"; fails=$((fails + 1)); fi; }

for ex in events ws; do
  arg=$([ $ex = ws ] && echo ws || echo ev)
  timeout 20 $M graph $arg /chatter /add_two_ints_server > "$OUT/wake_$ex.txt" 2>&1 & w=$!
  sleep 2
  ros2 run demo_nodes_cpp talker > /dev/null 2>&1 & pids+=($!)
  ros2 run demo_nodes_cpp listener > /dev/null 2>&1 & pids+=($!)
  sleep 1
  ros2 run demo_nodes_cpp add_two_ints_server > /dev/null 2>&1 & pids+=($!)
  wait $w
  check "$ex: graph wait returns once a C++ node appears (exit $?)" "$(grep -q '^/add_two_ints_server$' "$OUT/wake_$ex.txt"; echo $?)"
  sleep 3
  timeout 20 $M graph $arg chatter /talker,/listener,/add_two_ints_server > "$OUT/emela_$ex.txt" 2>&1
  cli "$OUT/cli_nodes.txt" /add_two_ints_server ros2 node list
  cli "$OUT/cli_topics.txt" /chatter ros2 topic list -t
  cli "$OUT/cli_services.txt" /add_two_ints ros2 service list -t
  cli "$OUT/cli_info.txt" SUBSCRIPTION ros2 topic info -v /chatter
  python3 -I - "$OUT" "$ex" <<'EOF' || fails=$((fails + 1))
import re, sys
out, ex = sys.argv[1], sys.argv[2]
mine = open(f"{out}/emela_{ex}.txt").read()
sections = {}
for block in mine.split("# ")[1:]:
    head, _, body = block.partition("\n")
    sections[head.split(":")[0].split(" ")[0]] = [l for l in body.splitlines() if l]
ours = lambda l: "emela_graph" not in l and "_ros2cli" not in l
def norm(lines): return sorted(l for l in lines if ours(l))
def cli(name): return norm(open(f"{out}/cli_{name}.txt").read().splitlines())
ok = True
for key in ["nodes", "topics", "services"]:
    a, b = norm(sections[key]), cli(key)
    same = a == b
    ok &= same
    print(("ok  " if same else "FAIL") + f" {ex}: {key} ({len(a)}) match ros2 {key[:-1] if key != 'services' else 'service'} list")
    if not same: print("  emela:", a, "\n  ros2: ", b)
def qos(s):
    h = re.search(r"KeepLast\(depth: (\d+)\)", s)
    hist = f"KEEP_LAST ({h.group(1)})" if h else ("KEEP_ALL" if "KeepAll" in s else "UNKNOWN")
    rel = "BEST_EFFORT" if "BestEffort" in s else "RELIABLE" if "Reliable" in s else "UNKNOWN"
    dur = "TRANSIENT_LOCAL" if "TransientLocal" in s else "VOLATILE" if "Volatile" in s else "UNKNOWN"
    return (hist, rel, dur)
a = sorted((l.split()[0], l.split()[1], l.split()[2]) + qos(l) for l in sections["endpoints"])
b = []
for ep in open(f"{out}/cli_info.txt").read().split("Node name: ")[1:]:
    f = dict(re.findall(r"^\s*([A-Za-z ()]+): (.*)$", ep, re.M))
    node = ep.splitlines()[0].strip()
    ns = f["Node namespace"].strip()
    full = ns + node if ns.endswith("/") else ns + "/" + node
    side = "P" if f["Endpoint type"].strip() == "PUBLISHER" else "S"
    b.append((side, full, f["Topic type"].strip(), f["History (Depth)"].strip(), f["Reliability"].strip(), f["Durability"].strip()))
b.sort()
same = a == b
ok &= same
print(("ok  " if same else "FAIL") + f" {ex}: endpoints of /chatter ({len(a)}) match ros2 topic info -v")
if not same: print("  emela:", a, "\n  ros2: ", b)
sys.exit(0 if ok else 1)
EOF
  kill -INT "${pids[@]}" 2>/dev/null; wait "${pids[@]}" 2>/dev/null; pids=()

  timeout 20 $M graph_two $arg /gr13_two > "$OUT/two_$ex.txt" 2>&1 & w=$!
  sleep 2
  ros2 run demo_nodes_cpp talker --ros-args -r __node:=gr13_two > /dev/null 2>&1 & t=$!
  wait $w; code=$?
  kill -INT $t; wait $t 2>/dev/null
  check "$ex: two nodes of one context both woke for a C++ node ($(tr '\n' ';' < "$OUT/two_$ex.txt")), exit $code" \
    "$(grep -q '^a saw' "$OUT/two_$ex.txt" && grep -q '^b saw' "$OUT/two_$ex.txt" && [ $code = 0 ]; echo $?)"

  $M graph_watch $arg > "$OUT/watch_$ex.txt" 2>&1 & w=$!
  sleep 2
  ros2 run demo_nodes_cpp talker --ros-args -r __node:=gr13_extra > /dev/null 2>&1 & t=$!
  sleep 3
  kill -INT $t; wait $t 2>/dev/null
  sleep 3
  kill -INT $w; wait $w; code=$?
  joined=$(grep -c 'gr13_extra' "$OUT/watch_$ex.txt")
  last=$(tail -1 "$OUT/watch_$ex.txt")
  check "$ex: graph_watch saw gr13_extra come ($joined lines) and go (last: $last), exit $code" \
    "$([ "$joined" -ge 1 ] && [[ "$last" != *gr13_extra* ]] && [ $code = 0 ]; echo $?)"
done
echo "outputs in $OUT"
[ $fails = 0 ] && echo OK || { echo "$fails FAILED"; exit 1; }
