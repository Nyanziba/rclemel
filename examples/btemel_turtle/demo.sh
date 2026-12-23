#!/bin/bash
# turtlesim, the tree and btemel's viewer together. Ctrl-C stops all of them.
#   PORT=8080 ROS_DOMAIN_ID=80 ./demo.sh      then open http://localhost:8080
# On another machine: ssh -L 8080:127.0.0.1:8080 <this one>
set -eo pipefail
cd "$(dirname "$0")"
here=$PWD
export PORT=${PORT:-8080} EMELA=${EMELA:-$HOME/.emela/bin/emela}
export FASTDDS_BUILTIN_TRANSPORTS=${FASTDDS_BUILTIN_TRANSPORTS:-SHM}
viewer=$here/../../../btemel/viewer
./run.sh build
(cd "$viewer" && "$EMELA" build)
# shellcheck disable=SC1091
source "${ROS_PREFIX:-/opt/ros/lyrical}/setup.bash"
trap 'trap - EXIT INT TERM; kill $(jobs -p) 2>/dev/null; wait' EXIT INT TERM
"$(ros2 pkg prefix turtlesim)/lib/turtlesim/turtlesim_node" &
(cd "$viewer" && BTEMEL_RUN=$here/run exec node target/emela/js/serve.mjs) &
target/emela/native/main
echo "The tree has ended; the record is in $here/run. Ctrl-C stops the viewer."
wait
