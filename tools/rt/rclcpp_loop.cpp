// The rclcpp side of docs/design/realtime.md.
//   rclcpp_loop loop [events]   the 500 Hz loop of rt_loop.emel: a 2 ms timer publishes one fixed
//                               Twist; rows as rt_probe.c, to $RCLEM_RT_OUT
//   rclcpp_loop seed            publishes a turtlesim Pose at 50 Hz (the latest sample the
//                               C-driven loop needs before it ticks)
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#include <geometry_msgs/msg/twist.hpp>
#include <rclcpp/experimental/executors/events_executor/events_executor.hpp>
#include <rclcpp/rclcpp.hpp>
#include <turtlesim_msgs/msg/pose.hpp>

using namespace std::chrono_literals;

static constexpr size_t kTicks = 10000;

static int64_t now_ns() {
  timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return int64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
}

int main(int argc, char **argv) {
  rclcpp::init(argc, argv);
  std::string mode = argc > 1 ? argv[1] : "loop";
  if (mode == "seed") {
    auto node = std::make_shared<rclcpp::Node>("rt_seed");
    auto pub = node->create_publisher<turtlesim_msgs::msg::Pose>("/turtle1/pose", 10);
    auto timer = node->create_wall_timer(20ms, [pub] { pub->publish(turtlesim_msgs::msg::Pose()); });
    rclcpp::spin(node);
    rclcpp::shutdown();
    return 0;
  }
  bool events = argc > 2 && std::string(argv[2]) == "events";
  auto node = std::make_shared<rclcpp::Node>("rt_loop_cpp");
  auto pub = node->create_publisher<geometry_msgs::msg::Twist>("rt_cmd", 10);
  geometry_msgs::msg::Twist twist;
  twist.linear.x = 0.5;
  twist.angular.z = 0.25;
  std::vector<std::array<int64_t, 3>> rows;
  rows.reserve(kTicks);
  std::shared_ptr<rclcpp::Executor> exec;
  if (events)
    exec = std::make_shared<rclcpp::experimental::executors::EventsExecutor>();
  else
    exec = std::make_shared<rclcpp::executors::SingleThreadedExecutor>();
  auto timer = node->create_wall_timer(2ms, [&](const rclcpp::TimerInfo &info) {
    pub->publish(twist);
    rows.push_back({info.expected_call_time.nanoseconds(), info.actual_call_time.nanoseconds(),
                    now_ns()});
    if (rows.size() == kTicks) exec->cancel();
  });
  exec->add_node(node);
  exec->spin();
  if (const char *path = std::getenv("RCLEM_RT_OUT")) {
    FILE *f = std::fopen(path, "w");
    if (!f) return 1;
    for (auto &r : rows)
      std::fprintf(f, "%lld %lld %lld\n", (long long)r[0], (long long)r[1], (long long)r[2]);
    std::fclose(f);
  }
  rclcpp::shutdown();
  return 0;
}
