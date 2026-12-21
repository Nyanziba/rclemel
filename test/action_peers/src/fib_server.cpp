// Fibonacci action server: accepts orders up to 40, feedback every 300 ms, accepts every cancel.
#include <chrono>
#include <memory>
#include <thread>
#include "example_interfaces/action/fibonacci.hpp"
#include "rclcpp/rclcpp.hpp"
#include "rclcpp_action/rclcpp_action.hpp"

using Fibonacci = example_interfaces::action::Fibonacci;
using Handle = rclcpp_action::ServerGoalHandle<Fibonacci>;

int main(int argc, char **argv) {
  rclcpp::init(argc, argv);
  auto node = rclcpp::Node::make_shared("rclcpp_fib_server");
  auto server = rclcpp_action::create_server<Fibonacci>(
    node, "fibonacci",
    [node](const rclcpp_action::GoalUUID &, std::shared_ptr<const Fibonacci::Goal> goal) {
      RCLCPP_INFO(node->get_logger(), "goal order %d", goal->order);
      return goal->order >= 0 && goal->order <= 40 ? rclcpp_action::GoalResponse::ACCEPT_AND_EXECUTE
                                                   : rclcpp_action::GoalResponse::REJECT;
    },
    [node](const std::shared_ptr<Handle>) {
      RCLCPP_INFO(node->get_logger(), "cancel requested");
      return rclcpp_action::CancelResponse::ACCEPT;
    },
    [node](const std::shared_ptr<Handle> h) {
      std::thread([node, h]() {
        auto result = std::make_shared<Fibonacci::Result>();
        auto feedback = std::make_shared<Fibonacci::Feedback>();
        feedback->sequence = {0, 1};
        for (int i = 1; i < h->get_goal()->order && rclcpp::ok(); i++) {
          if (h->is_canceling()) {
            result->sequence = feedback->sequence;
            h->canceled(result);
            RCLCPP_INFO(node->get_logger(), "goal canceled");
            return;
          }
          auto &s = feedback->sequence;
          s.push_back(s[s.size() - 1] + s[s.size() - 2]);
          h->publish_feedback(feedback);
          std::this_thread::sleep_for(std::chrono::milliseconds(300));
        }
        result->sequence = feedback->sequence;
        h->succeed(result);
        RCLCPP_INFO(node->get_logger(), "goal succeeded");
      }).detach();
    });
  rclcpp::spin(node);
  rclcpp::shutdown();
}
