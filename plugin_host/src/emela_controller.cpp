// The pluginlib class: serializes what the host passes with rclcpp, hands the CDR to the Emela fn
// bound with `@entry(Plugin.compute)` and deserializes the Twist it answers.
#include <memory>
#include <stdexcept>
#include <string>

#include "pluginlib/class_list_macros.hpp"
#include "rclcpp/serialization.hpp"
#include "rclcpp/serialized_message.hpp"
#include "rclemel_plugin_host/controller.hpp"
#include "rclemel_plugin_host/emela_library.hpp"

namespace rclemel_plugin_host
{

namespace
{

template<typename T>
Cdr serialize(const T & message)
{
  rclcpp::SerializedMessage out;
  rclcpp::Serialization<T>().serialize_message(&message, &out);
  const auto & raw = out.get_rcl_serialized_message();
  return Cdr(raw.buffer, raw.buffer + raw.buffer_length);
}

const char kTypes[] = "geometry_msgs/msg/PoseStamped nav_msgs/msg/Path geometry_msgs/msg/Twist";

}  // namespace

class EmelaController : public Controller
{
public:
  void configure(const std::string & emela_library) override
  {
    auto library = EmelaLibrary::open(emela_library);
    Cdr reply = library->compute({}, {});
    std::string types(reply.begin(), reply.end());
    if (types != std::string("t") + kTypes) {
      throw std::runtime_error(
              emela_library + ": `rclemel_compute` answered `" + types + "` to the type query, not `t" +
              kTypes + "`");
    }
    library_ = library;
  }

  geometry_msgs::msg::TwistStamped computeVelocityCommands(
    const geometry_msgs::msg::PoseStamped & pose, const nav_msgs::msg::Path & plan) override
  {
    if (!library_) {
      throw std::runtime_error("the Emela controller is not configured");
    }
    Cdr reply = library_->compute(serialize(pose), serialize(plan));
    if (reply.empty() || reply[0] != 'o') {
      std::string text(reply.begin() + (reply.empty() ? 0 : 1), reply.end());
      throw std::runtime_error("the Emela controller: " + text);
    }
    rclcpp::SerializedMessage in(reply.size() - 1);
    auto & raw = in.get_rcl_serialized_message();
    std::copy(reply.begin() + 1, reply.end(), raw.buffer);
    raw.buffer_length = reply.size() - 1;
    geometry_msgs::msg::TwistStamped command;
    rclcpp::Serialization<geometry_msgs::msg::Twist>().deserialize_message(&in, &command.twist);
    command.header = pose.header;
    return command;
  }

private:
  std::shared_ptr<EmelaLibrary> library_;
};

}  // namespace rclemel_plugin_host

PLUGINLIB_EXPORT_CLASS(rclemel_plugin_host::EmelaController, rclemel_plugin_host::Controller)
