// The plugin interface of this package: the data of nav2_core::Controller::computeVelocityCommands
// (Nav2 main passes the transformed plan with every call), so the host needs no Nav2. A Nav2 plugin
// keeps the same body and changes only the base class and the signatures
// (docs/design/pluginlib-host.md).
#pragma once

#include <string>

#include "geometry_msgs/msg/pose_stamped.hpp"
#include "geometry_msgs/msg/twist_stamped.hpp"
#include "nav_msgs/msg/path.hpp"

namespace rclemel_plugin_host
{

class Controller
{
public:
  virtual ~Controller() = default;
  virtual void configure(const std::string & emela_library) = 0;
  virtual geometry_msgs::msg::TwistStamped computeVelocityCommands(
    const geometry_msgs::msg::PoseStamped & pose, const nav_msgs::msg::Path & plan) = 0;
};

}  // namespace rclemel_plugin_host
