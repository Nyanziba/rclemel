#!/bin/bash
# Sends the requests of run.sh to one node and writes what it answers to <out-file>, its events to
# <out-file>.events. usage: requests.sh <out-file> <node command...> (the node is named emela_tune)
out=$1; shift
source /opt/ros/lyrical/setup.bash
export FASTDDS_BUILTIN_TRANSPORTS=${FASTDDS_BUILTIN_TRANSPORTS:-SHM}
N=/emela_tune
timeout 60 ros2 topic echo /parameter_events rcl_interfaces/msg/ParameterEvent --no-daemon --qos-depth 1000 > "$out.events" 2>&1 &
EV=$!
sleep 3
"$@" -p robot:=r1 > "$out.node" 2>&1 &
NODE=$!
for i in $(seq 1 30); do ros2 service list --no-daemon 2>/dev/null | grep -q "$N/list_parameters" && break; sleep 0.5; done
exec > "$out"
p() { echo "\$ ros2 param $*"; timeout 15 ros2 param "$@" --no-daemon 2>&1 | grep -v '^\[INFO\]'; echo "[exit ${PIPESTATUS[0]}]"; }
c() { echo "\$ ros2 service call $*"; timeout 15 ros2 service call "$@" 2>&1 | grep -v '^requester\|^waiting\|^$'; }
p list $N
p list $N --param-type
p get $N speed
p get $N robot
p get $N gains
p get $N nope
p describe $N speed robot count enabled
p describe $N nope
p set $N speed 0.8
p set $N speed 0.0
p set $N speed 2.5
p set $N speed 0.33
p set $N speed 1
p set $N robot r2
p set $N count 3
p set $N count 6
p set $N nope 1
p set $N enabled "[1,2]"
p get $N speed
p delete $N enabled
p dump $N
cat > "${out%/*}/load.yaml" <<'Y'
/emela_tune:
  ros__parameters:
    speed: 1.2
    count: 8
Y
p load $N "${out%/*}/load.yaml"
p get $N count
c $N/get_parameters rcl_interfaces/srv/GetParameters "{names: [speed, nope]}"
c $N/get_parameters rcl_interfaces/srv/GetParameters "{names: [count, robot]}"
c $N/get_parameter_types rcl_interfaces/srv/GetParameterTypes "{names: [speed, nope]}"
c $N/get_parameter_types rcl_interfaces/srv/GetParameterTypes "{names: [speed, gains, robot]}"
c $N/list_parameters rcl_interfaces/srv/ListParameters "{prefixes: [], depth: 1}"
c $N/set_parameters rcl_interfaces/srv/SetParameters "{parameters: [{name: count, value: {type: 2, integer_value: 2}}, {name: nope, value: {type: 2, integer_value: 1}}, {name: speed, value: {type: 3, double_value: 0.5}}]}"
c $N/set_parameters_atomically rcl_interfaces/srv/SetParametersAtomically "{parameters: [{name: count, value: {type: 2, integer_value: 4}}, {name: speed, value: {type: 3, double_value: 9.0}}]}"
c $N/set_parameters_atomically rcl_interfaces/srv/SetParametersAtomically "{parameters: [{name: count, value: {type: 2, integer_value: 10}}, {name: speed, value: {type: 3, double_value: 2.0}}]}"
c $N/set_parameters rcl_interfaces/srv/SetParameters "{parameters: [{name: speed, value: {type: 0}}]}"
c $N/set_parameters_atomically rcl_interfaces/srv/SetParametersAtomically "{parameters: [{name: count, value: {type: 2, integer_value: 4}}, {name: nope, value: {type: 2, integer_value: 1}}]}"
c $N/set_parameters_atomically rcl_interfaces/srv/SetParametersAtomically "{parameters: []}"
c $N/set_parameters rcl_interfaces/srv/SetParameters "{parameters: [{name: '', value: {type: 2, integer_value: 1}}]}"
c $N/set_parameters rcl_interfaces/srv/SetParameters "{parameters: [{name: count, value: {type: 11}}]}"
c $N/set_parameters_atomically rcl_interfaces/srv/SetParametersAtomically "{parameters: [{name: count, value: {type: 4, string_value: x}}, {name: robot, value: {type: 4, string_value: r2}}]}"
c $N/set_parameters_atomically rcl_interfaces/srv/SetParametersAtomically "{parameters: [{name: speed, value: {type: 0}}, {name: robot, value: {type: 4, string_value: r2}}]}"
p delete $N robot
p set $N gains "[0.5, 3.0]"
p set $N gains "[0.5, 2.0]"
p set $N speed 1000000000.0
p set $N speed .nan
p set $N speed .inf
p set $N count 3000000000
p dump $N
sleep 1
kill -INT $NODE; wait $NODE; echo "[node exit $?]"
sleep 1; kill $EV 2>/dev/null; wait $EV 2>/dev/null || true
