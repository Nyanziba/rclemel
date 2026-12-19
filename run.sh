#!/bin/bash
# emela build/run/test --target native with the ROS 2 headers and libraries (as ~/rclemela/run.sh,
# plus rosidl_runtime_c for service type support).
#   ./run.sh build      ./run.sh run -- listener      ./run.sh test (needs no ROS at all)
#   EMELA_CC_EXTRA="-fsanitize=thread -g" ./run.sh build    extra C compiler flags (stress.sh)
set -eo pipefail
ROS=${ROS_PREFIX:-/opt/ros/lyrical}
# shellcheck disable=SC1091
source "$ROS/setup.bash"
args=""
for d in "$ROS"/include/*/; do args+=" -I$d"; done
args+=" -L$ROS/lib -Wl,-rpath,$ROS/lib -lrcl -lrcl_yaml_param_parser -lrmw -lrmw_implementation -lrcutils -lrosidl_runtime_c -ldl ${EMELA_CC_EXTRA:-}"
export EMELA_CC_ARGS="$args"
export FASTDDS_BUILTIN_TRANSPORTS=${FASTDDS_BUILTIN_TRANSPORTS:-SHM}
cd "$(dirname "$0")"
cmd=${1:-run}; shift || true
exec "$HOME/.emela/bin/emela" "$cmd" --target native "$@"
