#!/bin/bash
# Sends the same `ros2 param` and `ros2 service call` requests to param_tune and to its rclcpp twin
# (ref_tune.cpp), and diffs what they answer. Run from the repository root after `./run.sh build`:
#
#   ROS_DOMAIN_ID=63 tools/param_parity/run.sh
#
# The only expected differences are rclcpp's built-in parameters (use_sim_time, qos_overrides.*,
# start_type_description_service).
set -e
root=$PWD
work=$(mktemp -d)
source /opt/ros/lyrical/setup.bash
cmake -S "$root/tools/param_parity" -B "$work/build" -DCMAKE_BUILD_TYPE=Release > "$work/cmake.log"
cmake --build "$work/build" -j4 > "$work/make.log"
"$root/tools/param_parity/requests.sh" "$work/ref.txt" "$work/build/ref_tune" --ros-args
"$root/tools/param_parity/requests.sh" "$work/emela.txt" "$root/target/emela/native/main" param_tune --ros-args
diff "$work/ref.txt" "$work/emela.txt" || true
diff <(grep -v -e sec: -e 'rclpy.ok' "$work/ref.txt.events") <(grep -v -e sec: -e 'rclpy.ok' "$work/emela.txt.events") && echo "events: identical"
echo "outputs in $work"
