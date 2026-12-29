#!/usr/bin/env bash
# Prints the EMELA_CC_ARGS of a native build that uses rclemel: the headers and libraries of each
# ROS prefix given, the C driver of `main driven`, and the rcl libraries.
#   tools/cc_args.sh /opt/ros/lyrical [more prefixes, first wins]
set -eo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
args=""
for p in "$@"; do
  for d in "$p"/include/*/; do
    if [ -d "$d" ]; then args+=" -I$d"; fi
  done
done
args+=" $root/src/driven/rclemel_driven.c"
for p in "$@"; do
  if [ -d "$p/lib" ]; then args+=" -L$p/lib -Wl,-rpath,$p/lib"; fi
done
args+=" -lrcl -lrcl_yaml_param_parser -lrmw -lrmw_implementation -lrcutils -lrosidl_runtime_c -ldl -Wl,--wrap=main -rdynamic"
echo "$args"
