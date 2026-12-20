#!/bin/bash
# Builds every program of the benchmark, runs the matrix alone on the machine and writes the
# report (bench/README.md).
#   bench/run.sh full                  the full matrix on a quiet machine (about 3 hours)
#   bench/run.sh smoke                 a few minutes: proves the harness, numbers are not results
#   bench/run.sh full --pin --repeats 3   anything after the profile goes to bench/run.py
set -eo pipefail
cd "$(dirname "$0")/.."
profile=${1:-smoke}
shift || true
# Timing-sensitive: run alone. On the shared WSL machine ~/bin/rclemel-exclusive waits until every
# other run has drained; elsewhere BENCH_RUNNER can name another wrapper, or none.
RUNNER=${BENCH_RUNNER-$HOME/bin/rclemel-exclusive}
[ -z "$RUNNER" ] || [ -x "$RUNNER" ] || { echo "BENCH_RUNNER $RUNNER is not executable"; exit 1; }
export ROS_DOMAIN_ID=${ROS_DOMAIN_ID:-69} FASTDDS_BUILTIN_TRANSPORTS=${FASTDDS_BUILTIN_TRANSPORTS:-SHM}
# shellcheck disable=SC1091
source /opt/ros/lyrical/setup.bash

./run.sh build > bench/build.log 2>&1 || { tail -20 bench/build.log; exit 1; }
# The micro case counts allocations on a second build whose runtime prints them at exit.
EMELA_CC_EXTRA="${EMELA_CC_EXTRA:-} -DEMELA_ALLOC_STATS" ./run.sh build --out-dir target/emela/native-alloc \
  >> bench/build.log 2>&1 || { tail -20 bench/build.log; exit 1; }
cmake -S bench/cpp -B bench/build -DCMAKE_BUILD_TYPE=Release > bench/cmake.log 2>&1
cmake --build bench/build -j4 >> bench/cmake.log 2>&1 || { tail -20 bench/cmake.log; exit 1; }
# A venv for matplotlib only; it sees the system packages (rclpy). --without-pip because Debian's
# python3 has no ensurepip; the system pip installs into the venv.
[ -x bench/.venv/bin/python ] || python3 -m venv --without-pip --system-site-packages bench/.venv
bench/.venv/bin/python -c 'import matplotlib' 2>/dev/null || bench/.venv/bin/python -m pip install -q matplotlib

out=bench/results/$(date +%Y%m%d-%H%M%S)-$profile
echo "waiting for ${RUNNER:-nothing}, then running into $out"
$RUNNER bench/.venv/bin/python bench/run.py --profile "$profile" --out "$out" "$@"
bench/.venv/bin/python bench/report.py "$out"
