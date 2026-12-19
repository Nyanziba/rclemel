#!/bin/bash
# The #15 measurements (docs/design/zero-copy.md). Builds into $OUT (default /tmp/zero-copy-bench).
#   bench/zero-copy/run.sh probe            loans on installed plain types
#   bench/zero-copy/run.sh bench [count] [reps]   serialized vs loaned, four QoS configurations
#   bench/zero-copy/run.sh codec            the Emela side
# Timing runs belong in ~/bin/rclemel-exclusive on the shared WSL machine, e.g.
#   ~/bin/rclemel-exclusive bench/zero-copy/run.sh bench > bench.log; ... run.sh codec (3 times)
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
  if ! ZC15_MIN=1024 LD_PRELOAD=./memcount.so ./bench pub "zc15_msgs/msg/$1" "$2" "$3" 100 > pub.out 2> pub.err; then
    kill $sp 2> /dev/null; wait $sp 2> /dev/null
    echo "## $1 $2 FAILED: $(grep -v memcount pub.err | tail -1)"
    return 0
  fi
  wait $sp
  local size pb sb
  size=$(grep -o "size [0-9]*" pub.out | head -1 | cut -d' ' -f2)
  pb=$(grep -o "calls >= 1024 B, [0-9]*" pub.err | awk '{print $NF}')
  sb=$(grep -o "calls >= 1024 B, [0-9]*" sub.err | awk '{print $NF}')
  got=$(grep -o "latency.* n=[0-9]*" sub.out | grep -o "n=[0-9]*$" | cut -d= -f2)
  echo "## $1 $2 size=$size got=$got pub_copies/msg=$(awk -v b="$pb" -v n="$3" -v s="$size" 'BEGIN{printf "%.2f", b/(n*s)}') sub_copies/msg=$(awk -v b="$sb" -v n="$got" -v s="$size" 'BEGIN{printf "%.2f", b/(n*s)}')"
  grep -h -E "pub_cost|latency" pub.out sub.out | sed 's/^/  /'
}

case ${1:-bench} in
  probe)
    build
    for t in geometry_msgs/msg/Accel geometry_msgs/msg/PoseWithCovariance zc15_msgs/msg/Blob64K; do
      echo "=== $t"; "$OUT/probe" "$t" 1
    done
    echo "=== geometry_msgs/msg/Accel with ROS_DISABLE_LOANED_MESSAGES=1"
    ROS_DISABLE_LOANED_MESSAGES=1 "$OUT/probe" geometry_msgs/msg/Accel 1 ;;
  bench)
    build
    n=${2:-200}
    echo "date $(date -Is) host $(hostname) nproc $(nproc)"
    for rep in $(seq 1 "${3:-3}"); do
      # default: rmw's QoS (data sharing off, synchronous, PREALLOCATED_WITH_REALLOC)
      # xml: RMW_FASTRTPS_USE_QOS_FROM_XML=1, Fast DDS defaults (data sharing AUTO)
      # xml-ds-off: as default but through the XML path (only data sharing off): isolates data sharing
      # xml-ds-sync: data sharing on with rmw's synchronous mode and REALLOC history
      for cfg in default xml xml-ds-off xml-ds-sync; do
        echo "######## rep $rep $cfg load $(cut -d' ' -f1-3 /proc/loadavg)"
        for t in Blob64K Blob1M Blob4M; do
          for m in ser typed loan view; do
            case $cfg in
              default) pair "$t" "$m" "$n" ;;
              xml) RMW_FASTRTPS_USE_QOS_FROM_XML=1 pair "$t" "$m" "$n" ;;
              *) RMW_FASTRTPS_USE_QOS_FROM_XML=1 FASTDDS_DEFAULT_PROFILES_FILE="$HERE/profiles/$cfg.xml" pair "$t" "$m" "$n" ;;
            esac
          done
        done
      done
    done ;;
  codec)
    gcc -O2 -U_FORTIFY_SOURCE -shared -fPIC -o "$OUT/memcount.so" "$HERE/memcount.c" -ldl
    rm -rf "$OUT/codec" && cp -r "$HERE/codec" "$OUT/codec"
    cd "$OUT/codec" && "$HOME/.emela/bin/emela" build --target native > build.log 2>&1
    TIMEFORMAT=%R
    for spec in "bulk 1048576 0" "bulk 1048576 200" "reader 1048576 200" "bulk 4194304 0" "bulk 4194304 50" \
                "perbyte 65536 0" "perbyte 65536 10" "perbyte 262144 0" "perbyte 262144 5"; do
      read -r mode n k <<< "$spec"
      t=$( { time ZC15_MIN=1024 LD_PRELOAD="$OUT/memcount.so" target/emela/native/main "$mode" "$n" "$k" > out.txt 2> err.txt; } 2>&1 )
      echo "$spec time=${t}s $(grep -o 'calls.*' err.txt)"
    done ;;
  *) echo "usage: $0 probe|bench [count]|codec" >&2; exit 2 ;;
esac
