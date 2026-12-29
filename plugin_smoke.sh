#!/bin/bash
# Plugin mode (docs/design/pluginlib-host.md): builds the program as a shared library, builds the
# C++ package plugin_host with its pluginlib class, and runs the host's checks. Needs no ROS graph.
#   ./plugin_smoke.sh          build, check, bench
#   ONLY=race ./plugin_smoke.sh   two threads call the export with no lock (expected to go wrong)
set -eo pipefail
cd "$(dirname "$0")"
ROS=${ROS_PREFIX:-/opt/ros/lyrical}
# shellcheck disable=SC1091
source "$ROS/setup.bash"
OUT=$PWD/target/emela/native-so
PKG=$PWD/target/plugin_host
LIB=$OUT/librclemel.so

args=""
for d in "$ROS"/include/*/; do args+=" -I$d"; done
args+=" -L$ROS/lib -Wl,-rpath,$ROS/lib -lrcl -lrmw -lrmw_implementation -lrcutils -lrosidl_runtime_c -ldl"
args+=" -shared -fPIC -Wl,--version-script=$PWD/plugin_host/exports.map"
if [ -z "$ONLY" ] || [ "$ONLY" = build ]; then
  echo "=== the program as a shared library"
  EMELA_CC_ARGS="$args" "$HOME/.emela/bin/emela" build --target native --out-dir "$OUT"
  cp "$OUT/main" "$LIB"
  nm -D --defined-only "$LIB" | grep -E ' T ' | sed 's/^/     /'
  echo "=== plugin_host"
  cmake -S plugin_host -B "$PKG/build" -DCMAKE_INSTALL_PREFIX="$PKG/install" -DCMAKE_BUILD_TYPE=Release > "$PKG.cmake.log" 2>&1 || { tail -40 "$PKG.cmake.log"; exit 1; }
  cmake --build "$PKG/build" -j4 > "$PKG.build.log" || { tail -40 "$PKG.build.log"; exit 1; }
  cmake --install "$PKG/build" > /dev/null
fi
export AMENT_PREFIX_PATH=$PKG/install:$AMENT_PREFIX_PATH LD_LIBRARY_PATH=$PKG/install/lib:$LD_LIBRARY_PATH
HOST=$PKG/install/lib/rclemel_plugin_host/emela_plugin_host
for mode in check bench race; do
  if { [ -z "$ONLY" ] && [ $mode != race ]; } || [ "$ONLY" = $mode ]; then
    echo "=== $mode"
    if [ $mode = race ]; then
      set +e
      "$HOST" "$LIB" race; echo "race exit $?"
    else
      "$HOST" "$LIB" $mode
    fi
  fi
done
