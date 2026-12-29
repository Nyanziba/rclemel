#!/usr/bin/env bash
# Regenerates the interface modules in src/ and test/golden_test.emel from the installed ROS 2.
#   tools/gen_interfaces.sh            rewrite what changed
#   tools/gen_interfaces.sh --check    write nothing; exit 1 when a committed file is stale
# The package list below is the only list: dependencies come from the closure.
set -euo pipefail
here=$(cd "$(dirname "$0")/.." && pwd)
if [ -z "${AMENT_PREFIX_PATH:-}" ]; then
  set +u
  source /opt/ros/lyrical/setup.bash
  set -u
fi
export RMW_IMPLEMENTATION=rmw_fastrtps_cpp
export PYTHONPATH="$here/tools${PYTHONPATH:+:$PYTHONPATH}"

packages=(std_msgs geometry_msgs example_interfaces turtlesim_msgs rcl_interfaces lifecycle_msgs action_msgs)

status=0
python3 -m rosidl_generator_emela --out "$here/src" --prune "$@" "${packages[@]}" || status=$?
python3 -m rosidl_generator_emela.golden --out "$here/test/golden_test.emel" "$@" "${packages[@]}" || status=$?
exit $status
