#!/bin/bash
# The #15 measurements (docs/design/zero-copy.md). Builds into $OUT (default /tmp/zero-copy-bench).
#   bench/zero-copy/run.sh probe            loans on installed plain types
#   bench/zero-copy/run.sh bench [count]    serialized vs loaned, with and without data sharing
#   bench/zero-copy/run.sh codec            the Emela side
# Timing runs belong in ~/bin/rclemel-exclusive on the shared WSL machine.
set -eo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=${OUT:-/tmp/zero-copy-bench}
ROS=${ROS_PREFIX:-/opt/ros/lyrical}
export ROS_DOMAIN_ID=${ROS_DOMAIN_ID:-72} FASTDDS_BUILTIN_TRANSPORTS=${FASTDDS_BUILTIN_TRANSPORTS:-SHM}
mkdir -p "$OUT"
# shellcheck disable=SC1091
source "$ROS/setup.bash"
inc=""; for d in "$ROS"/include/*/; do inc+=" -I$d"; done
cc_ros() { gcc -O2 -Wall -Wno-unused-result -o "$OUT/$1" "$HERE/$1.c" $inc -L"$ROS/lib" -Wl,-rpath,"$ROS/lib" -lrcl -lrmw -lrmw_implementation -lrcutils -lrosidl_runtime_c -ldl; }

build() {
  if [ ! -f "$OUT/ws/install/setup.bash" ]; then
    mkdir -p "$OUT/ws/src" && cp -r "$HERE/zc15_msgs" "$OUT/ws/src/"
    (cd "$OUT/ws" && colcon build --packages-select zc15_msgs > build.log 2>&1)
  fi
  # shellcheck disable=SC1091
  source "$OUT/ws/install/setup.bash"
  cc_ros probe; cc_ros bench
  gcc -O2 -U_FORTIFY_SOURCE -shared -fPIC -o "$OUT/memcount.so" "$HERE/memcount.c" -ldl
}

pair() { # type mode count
  cd "$OUT"
  ZC15_MIN=1024 LD_PRELOAD=./memcount.so ./bench sub "zc15_msgs/msg/$1" "$2" "$3" > sub.out 2> sub.err &
  local sp=$!
  sleep 0.3
  ZC15_MIN=1024 LD_PRELOAD=./memcount.so ./bench pub "zc15_msgs/msg/$1" "$2" "$3" 100 > pub.out 2> pub.err
  wait $sp
  local size pb sb
  size=$(grep -o "size [0-9]*" pub.out | head -1 | cut -d' ' -f2)
  pb=$(grep -o "calls >= 1024 B, [0-9]*" pub.err | awk '{print $NF}')
  sb=$(grep -o "calls >= 1024 B, [0-9]*" sub.err | awk '{print $NF}')
  echo "## $1 $2 size=$size pub_copies/msg=$(echo "scale=2; $pb/($3*$size)" | bc) sub_copies/msg=$(echo "scale=2; $sb/($3*$size)" | bc)"
  grep -h -E "pub_cost|latency" pub.out sub.out | sed 's/^/  /'
}

case ${1:-bench} in
  probe)
    build
    for t in geometry_msgs/msg/Accel geometry_msgs/msg/PoseWithCovariance zc15_msgs/msg/Blob64K; do
      echo "=== $t"; "$OUT/probe" "$t" 1
    done ;;
  bench)
    build
    n=${2:-200}
    for ds in 0 1; do
      echo "######## RMW_FASTRTPS_USE_QOS_FROM_XML=$ds"
      for t in Blob64K Blob1M Blob4M; do
        for m in ser typed loan view; do RMW_FASTRTPS_USE_QOS_FROM_XML=$ds pair "$t" "$m" "$n"; done
      done
    done ;;
  codec)
    gcc -O2 -U_FORTIFY_SOURCE -shared -fPIC -o "$OUT/memcount.so" "$HERE/memcount.c" -ldl
    rm -rf "$OUT/codec" && cp -r "$HERE/codec" "$OUT/codec"
    cd "$OUT/codec" && "$HOME/.emela/bin/emela" build --target native > build.log 2>&1
    TIMEFORMAT=%R
    for spec in "bulk 1048576 0" "bulk 1048576 200" "reader 1048576 200" "bulk 65536 0" "perbyte 65536 10" "perbyte 262144 5"; do
      read -r mode n k <<< "$spec"
      t=$( { time ZC15_MIN=1024 LD_PRELOAD="$OUT/memcount.so" target/emela/native/main "$mode" "$n" "$k" > out.txt 2> err.txt; } 2>&1 )
      echo "$spec time=${t}s $(grep -o 'calls.*' err.txt)"
    done ;;
  *) echo "usage: $0 probe|bench [count]|codec" >&2; exit 2 ;;
esac
