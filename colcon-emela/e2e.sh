#!/usr/bin/env bash
# End-to-end check of colcon-emela: a throwaway workspace with rclemel and a talker written in
# Emela that depends on std_msgs. `colcon build`, `ros2 run`, `colcon test` (passing, then failing).
#   colcon-emela/e2e.sh [workdir]      ROS_DOMAIN_ID defaults to 78
set -eo pipefail
repo=$(cd "$(dirname "$0")/.." && pwd)
ws=${1:-$(mktemp -d)}
export ROS_DOMAIN_ID=${ROS_DOMAIN_ID:-78} FASTDDS_BUILTIN_TRANSPORTS=SHM
source /opt/ros/lyrical/setup.bash
fail() { echo "FAIL: $*"; exit 1; }

python3 -m venv --without-pip --system-site-packages "$ws/venv"
python3 -m pip --python "$ws/venv/bin/python" install -q --no-build-isolation "$repo/colcon-emela"
colcon() { "$ws/venv/bin/python" -m colcon "$@"; }

pkg=$ws/src/emela_talker
rm -rf "$pkg"
mkdir -p "$pkg/src" "$pkg/test"
cat > "$pkg/package.xml" <<'X'
<?xml version="1.0"?>
<package format="3">
  <name>emela_talker</name>
  <version>0.1.0</version>
  <description>A talker in Emela</description>
  <maintainer email="noreply@example.com">e2e</maintainer>
  <license>Apache-2.0</license>
  <depend>rclemel</depend>
  <depend>std_msgs</depend>
  <export>
    <build_type>emela</build_type>
  </export>
</package>
X
cat > "$pkg/Pome.toml" <<'X'
[pome]
name = "example.com/emela_talker"
version = "0.1.0"
emela = "0.29.3"

[build]
target = "native"
X
cat > "$pkg/src/talker.emel" <<'X'
import Rclemela.Rcl.{Publish, Tick}
import StdMsgs.{StringMsg}
import Std.State.{State}

pub fn talk(chatter: use Publish[StringMsg], tick: use Tick) {
  State.run(1, || {
    Rcl.every(tick, |_| {
      st <- State[Int]
      n = st.get()
      chatter.publish(StringMsg(data: "Hello from Emela: #{n}"))
      st.set(n + 1)
    })
  })
  ()
}
X
cat > "$pkg/src/main.emel" <<'X'
import Rclemela.Rcl.{Events, Node, Publisher, Rcl, Timer}
import Rclemela.Rcl.Qos
import StdMsgs.{StringMsg}
import Talker
import Std.Duration
import Std.Process.{Process}

fn main() {
  with Process(), Rcl(executor: Events), Node(name: "emela_talker", namespace: "/") {
    with chatter = Publisher[StringMsg](topic: "chatter", qos: Qos.keep_last(10)), tick = Timer(period: Duration.milliseconds(200)) {
      Talker.talk(chatter, tick)
    }
  }
}
X
cat > "$pkg/test/talker_test.emel" <<'X'
import Rclemela.Rcl.{Node, Publisher, Ros, Timer}
import Rclemela.Rcl.Qos
import Rclemela.Rcl.Sim
import StdMsgs.{StringMsg}
import Talker
import Std.Clock.{Clock}
import Std.Duration
import Std.Task.{Task}

@test
fn talks_once_per_period() {
  (_, world) = Rcl.simulate(|| {
    ros <- Ros
    clock <- Clock
    with Node(name: "t", namespace: "/") {
      with chatter = Publisher[StringMsg](topic: "chatter", qos: Qos.keep_last(10)), tick = Timer(period: Duration.milliseconds(200)) {
        with tasks = Task.Group() {
          tasks.start(|| Talker.talk(chatter, tick))
          clock.sleep(500)
          ros.shutdown()
        }
      }
    }
  })
  sent: List[StringMsg] = Sim.messages(world, "/chatter")
  assert sent == [StringMsg(data: "Hello from Emela: 1"), StringMsg(data: "Hello from Emela: 2")]
}
X

cd "$ws"
echo "=== colcon build"
colcon build --base-paths "$repo" src --event-handlers console_cohesion+
echo "=== colcon build again"
colcon build --base-paths "$repo" src
source install/setup.bash
echo "=== ros2 pkg prefix"
ros2 pkg prefix rclemel
[ "$(ros2 pkg executables emela_talker)" = "emela_talker emela_talker" ] || fail "ros2 pkg executables"
cat install/rclemel/share/ament_index/resource_index/emela_packages/rclemel; echo

echo "=== ros2 run emela_talker emela_talker, heard by ros2 topic echo"
ros2 run emela_talker emela_talker > talker.log 2>&1 &
talker=$!
heard=$(timeout 20 ros2 topic echo --once --no-daemon /chatter std_msgs/msg/String || true)
kill -INT $talker; wait $talker && rc=0 || rc=$?
echo "$heard"
echo "talker exit $rc after SIGINT"
grep -q "Hello from Emela" <<<"$heard" || fail "nothing heard on /chatter"
[ $rc -eq 0 ] || fail "talker exit $rc"

echo "=== colcon test (passing)"
colcon test --packages-select emela_talker --return-code-on-test-failure --event-handlers console_direct+ \
  || fail "colcon test failed"

echo "=== colcon test (a failing test must fail the run)"
sed 's/Hello from Emela: 2/Hello from Emela: 99/; s/talks_once_per_period/fails_on_purpose/' \
  "$pkg/test/talker_test.emel" > "$pkg/test/failing_test.emel"
colcon test --packages-select emela_talker --return-code-on-test-failure > failing.log 2>&1 && rc=0 || rc=$?
tail -4 failing.log
[ $rc -eq 1 ] || fail "colcon test exit $rc with a failing test"
grep -q "1 package had test failures: emela_talker" failing.log || fail "no test failure reported"
if grep -q "package failed" failing.log; then fail "the test task itself failed"; fi
rm "$pkg/test/failing_test.emel"
echo "PASS: $ws"
