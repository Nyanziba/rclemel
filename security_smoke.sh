#!/bin/bash
# SROS2 smoke (issue #47): Emela nodes and rclcpp demo nodes under ROS_SECURITY_STRATEGY=Enforce,
# with keys from `ros2 security`. Needs a native build (./run.sh build) and the sros2 and
# demo_nodes_cpp packages. Exits 1 if any case differs from what it expects.
cd "$(dirname "$0")" || exit 2
# shellcheck disable=SC1091
source /opt/ros/lyrical/setup.bash
export ROS_DOMAIN_ID=${ROS_DOMAIN_ID:-77} FASTDDS_BUILTIN_TRANSPORTS=SHM RCUTILS_LOGGING_USE_STDOUT=0
export RMW_IMPLEMENTATION=rmw_fastrtps_cpp
unset ROS_SECURITY_ENABLE ROS_SECURITY_STRATEGY ROS_SECURITY_KEYSTORE
M=target/emela/native/main
CPP=/opt/ros/lyrical/lib/demo_nodes_cpp
[ -x "$M" ] || { echo "no $M: run ./run.sh build first"; exit 2; }
[ -x "$CPP/listener" ] || { echo "no demo_nodes_cpp"; exit 2; }

WORK=$(mktemp -d)
trap 'kill $(jobs -p) 2> /dev/null; rm -rf "$WORK"' EXIT
KS=$WORK/keystore
FOREIGN_KS=$WORK/foreign
ros2 security create_keystore "$KS" > /dev/null || exit 2
ros2 security create_keystore "$FOREIGN_KS" > /dev/null || exit 2
for e in talker listener denied; do
  ros2 security create_enclave "$KS" "/talker_listener/$e" > /dev/null || exit 2
done
ros2 security create_enclave "$FOREIGN_KS" /talker_listener/talker > /dev/null || exit 2
# The denied enclave may log and use parameter events, but not touch chatter.
cat > "$WORK/denied.xml" <<'XML'
<?xml version="1.0" encoding="UTF-8"?>
<policy version="0.2.0">
  <enclaves>
    <enclave path="/talker_listener/denied">
      <profiles>
        <profile ns="/" node="listener">
          <topics publish="ALLOW" subscribe="ALLOW">
            <topic>rosout</topic>
            <topic>parameter_events</topic>
          </topics>
        </profile>
      </profiles>
    </enclave>
  </enclaves>
</policy>
XML
ros2 security create_permission "$KS" /talker_listener/denied "$WORK/denied.xml" > /dev/null || exit 2

SECURE=(env ROS_SECURITY_KEYSTORE="$KS" ROS_SECURITY_ENABLE=true ROS_SECURITY_STRATEGY=Enforce)
FOREIGN=(env ROS_SECURITY_KEYSTORE="$FOREIGN_KS" ROS_SECURITY_ENABLE=true ROS_SECURITY_STRATEGY=Enforce)
T=(timeout -k 10 --preserve-status -s INT)
fails=0

# case_ <name> heard|silent|refused <listener command> -- <talker command>
# Every case needs the talker to have published at least 3 times. Its exit code is only printed:
# with security on, the rclcpp demo talker can take over 10 s to stop after SIGINT.
#   heard    the listener got at least one message
#   silent   the listener ran until SIGINT (exit 0) and got nothing
#   refused  the listener failed creating its subscription (access control) and got nothing
case_() {
  local name=$1 expect=$2 lcmd=() tcmd=()
  shift 2
  while [ "$1" != "--" ]; do lcmd+=("$1"); shift; done
  shift
  tcmd=("$@")
  "${T[@]}" 9 "${lcmd[@]}" > "$WORK/l.log" 2>&1 &
  local l=$!
  sleep 2
  "${T[@]}" 6 "${tcmd[@]}" > "$WORK/t.log" 2>&1
  local t=$?
  wait $l
  local le=$? heard
  heard=$(grep -c 'I heard' "$WORK/l.log")
  local ok=no
  if [ "$(grep -c Publishing "$WORK/t.log")" -ge 3 ]; then
    case $expect in
      heard) [ "$heard" -gt 0 ] && ok=yes ;;
      silent) [ "$heard" -eq 0 ] && [ $le -eq 0 ] && ok=yes ;;
      refused) [ "$heard" -eq 0 ] && [ $le -ne 0 ] && grep -q 'rcl_subscription_init: create_datareader() could not create data reader' "$WORK/l.log" && ok=yes ;;
    esac
  fi
  [ $ok = yes ] || fails=$((fails + 1))
  printf '%s %-7s %-56s heard %2d, listener exit %d, talker exit %d\n' \
    "$([ $ok = yes ] && echo PASS || echo FAIL)" "$expect" "$name" "$heard" "$le" "$t"
  if [ $ok != yes ]; then
    sed 's/^/     listener| /' "$WORK/l.log" | head -8
    sed 's/^/     talker| /' "$WORK/t.log" | head -8
  fi
}

enc() { echo "--ros-args --enclave /talker_listener/$1"; }

# shellcheck disable=SC2046
{
  case_ "Emela talker -> rclcpp listener" heard \
    "${SECURE[@]}" "$CPP/listener" $(enc listener) -- "${SECURE[@]}" "$M" talker $(enc talker)
  case_ "rclcpp talker -> Emela listener" heard \
    "${SECURE[@]}" "$M" listener $(enc listener) -- "${SECURE[@]}" "$CPP/talker" $(enc talker)
  case_ "Emela talker -> Emela listener" heard \
    "${SECURE[@]}" "$M" listener $(enc listener) -- "${SECURE[@]}" "$M" talker $(enc talker)
  case_ "secure Emela talker -> unsecured Emela listener" silent \
    "$M" listener -- "${SECURE[@]}" "$M" talker $(enc talker)
  case_ "secure Emela talker -> unsecured rclcpp listener" silent \
    "$CPP/listener" -- "${SECURE[@]}" "$M" talker $(enc talker)
  case_ "Emela talker, other CA -> rclcpp listener" silent \
    "${SECURE[@]}" "$CPP/listener" $(enc listener) -- "${FOREIGN[@]}" "$M" talker $(enc talker)
  case_ "rclcpp talker, other CA -> Emela listener" silent \
    "${SECURE[@]}" "$M" listener $(enc listener) -- "${FOREIGN[@]}" "$CPP/talker" $(enc talker)
  case_ "Emela listener without chatter permission" refused \
    "${SECURE[@]}" "$M" listener $(enc denied) -- "${SECURE[@]}" "$CPP/talker" $(enc talker)
}

# Enforce with an enclave that does not exist: rcl_init refuses, Rcl fails with its message.
out=$("${SECURE[@]}" timeout 5 "$M" talker --ros-args --enclave /talker_listener/missing 2>&1)
code=$?
if [ $code -ne 0 ] && grep -q 'RclError(message: "rcl_init: SECURITY ERROR' <<< "$out" && ! grep -q Publishing <<< "$out"; then
  echo "PASS refused Emela talker with a missing enclave, exit $code"
else
  fails=$((fails + 1))
  echo "FAIL refused Emela talker with a missing enclave, exit $code"
  head -8 <<< "$out"
fi

# Enforce with no --enclave: enclave / has no keys, so the node fails to open.
out=$("${SECURE[@]}" timeout 5 "$M" talker 2>&1)
code=$?
if [ $code -ne 0 ] && grep -q "rcl_node_init: couldn't find all security files" <<< "$out"; then
  echo "PASS refused Emela talker with no --enclave, exit $code"
else
  fails=$((fails + 1))
  echo "FAIL refused Emela talker with no --enclave, exit $code"
  head -8 <<< "$out"
fi

echo "failures: $fails"
[ $fails -eq 0 ]
