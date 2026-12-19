#!/bin/bash
# emela build/run/test --target native with the ROS 2 headers and libraries.
#   ./run.sh run      ./run.sh build      ./run.sh test
set -eo pipefail
ROS=${ROS_PREFIX:-/opt/ros/lyrical}
# shellcheck disable=SC1091
source "$ROS/setup.bash"
args=""
for d in "$ROS"/include/*/; do args+=" -I$d"; done
args+=" -L$ROS/lib -Wl,-rpath,$ROS/lib -lrcl -lrmw -lrcutils -ldl"
export EMELA_CC_ARGS="$args"
# WSL: UDP multicast discovery does not get through; same-host shared memory does.
export FASTDDS_BUILTIN_TRANSPORTS=${FASTDDS_BUILTIN_TRANSPORTS:-SHM}
cd "$(dirname "$0")"
cmd=${1:-run}; shift || true
exec "$HOME/.emela/bin/emela" "$cmd" --target native "$@"
