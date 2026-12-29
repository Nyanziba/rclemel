// Fibonacci action client: fib_client <order> [cancel_after_ms]. Prints feedback and the result.
#include <chrono>
#include <cstdlib>
#include <memory>
#include "example_interfaces/action/fibonacci.hpp"
#include "rclcpp/rclcpp.hpp"
#include "rclcpp_action/rclcpp_action.hpp"

using Fibonacci = example_interfaces::action::Fibonacci;
using namespace std::chrono_literals;

static std::string seq(const std::vector<int32_t> &v) {
  std::string s = "[";
  for (size_t i = 0; i < v.size(); i++) s += (i ? ", " : "") + std::to_string(v[i]);
  return s + "]";
}

int main(int argc, char **argv) {
  rclcpp::init(argc, argv);
  int order = argc > 1 ? std::atoi(argv[1]) : 5;
  int cancel_ms = argc > 2 ? std::atoi(argv[2]) : -1;
  auto node = rclcpp::Node::make_shared("rclcpp_fib_client");
  auto client = rclcpp_action::create_client<Fibonacci>(node, "fibonacci");
  if (!client->wait_for_action_server(10s)) {
    std::printf("no server\n");
    return 2;
  }
  rclcpp_action::Client<Fibonacci>::SendGoalOptions opts;
  opts.feedback_callback = [](auto, auto fb) { std::printf("Feedback: %s\n", seq(fb->sequence).c_str()); std::fflush(stdout); };
  Fibonacci::Goal goal;
  goal.order = order;
  auto gh_future = client->async_send_goal(goal, opts);
  if (rclcpp::spin_until_future_complete(node, gh_future, 10s) != rclcpp::FutureReturnCode::SUCCESS) return 3;
  auto gh = gh_future.get();
  if (!gh) {
    std::printf("Goal rejected\n");
    return 0;
  }
  auto result_future = client->async_get_result(gh);
  if (cancel_ms >= 0) {
    rclcpp::spin_until_future_complete(node, result_future, std::chrono::milliseconds(cancel_ms));
    auto cancel_future = client->async_cancel_goal(gh);
    rclcpp::spin_until_future_complete(node, cancel_future, 5s);
    auto c = cancel_future.get();
    std::printf("Cancel response: code %d, goals canceling %zu\n", c->return_code, c->goals_canceling.size());
  }
  if (rclcpp::spin_until_future_complete(node, result_future, 30s) != rclcpp::FutureReturnCode::SUCCESS) return 4;
  auto r = result_future.get();
  const char *code = r.code == rclcpp_action::ResultCode::SUCCEEDED ? "SUCCEEDED"
                     : r.code == rclcpp_action::ResultCode::CANCELED ? "CANCELED"
                     : r.code == rclcpp_action::ResultCode::ABORTED ? "ABORTED" : "UNKNOWN";
  std::printf("Result: %s %s\n", code, seq(r.result->sequence).c_str());
  rclcpp::shutdown();
  return 0;
}
