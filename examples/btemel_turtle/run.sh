#!/bin/bash
# emela build/run --target native with the ROS 2 headers and libraries.
#   ./run.sh run      needs turtlesim_node on the same ROS_DOMAIN_ID, and btemel beside this repository
set -eo pipefail
cd "$(dirname "$0")"
ROS=${ROS_PREFIX:-/opt/ros/lyrical}
# shellcheck disable=SC1091
source "$ROS/setup.bash"
EMELA_CC_ARGS="$(../../tools/cc_args.sh "$ROS") ${EMELA_CC_EXTRA:-}"
export EMELA_CC_ARGS
export FASTDDS_BUILTIN_TRANSPORTS=${FASTDDS_BUILTIN_TRANSPORTS:-SHM}
exec "${EMELA:-$HOME/.emela/bin/emela}" "${1:-run}" --target native
