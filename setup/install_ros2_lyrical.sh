#!/bin/bash
# ROS 2 Lyrical Luth を deb で入れる。ROS の apt リポジトリは登録済み (/etc/apt/sources.list.d/ros2.sources)。
set -euo pipefail
sudo apt-get update
sudo apt-get install -y ros-lyrical-ros-base ros-dev-tools \
  ros-lyrical-demo-nodes-cpp ros-lyrical-demo-nodes-py ros-lyrical-turtlesim
grep -q "/opt/ros/lyrical/setup.bash" ~/.bashrc || echo "source /opt/ros/lyrical/setup.bash" >> ~/.bashrc
echo "=== done: $(ls /opt/ros)"
