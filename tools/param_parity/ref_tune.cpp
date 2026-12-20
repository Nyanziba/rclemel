// The rclcpp twin of src/examples/param_tune.emel: the same parameters, descriptors and check.
#include <rclcpp/rclcpp.hpp>

using rcl_interfaces::msg::FloatingPointRange;
using rcl_interfaces::msg::IntegerRange;
using rcl_interfaces::msg::ParameterDescriptor;
using rcl_interfaces::msg::SetParametersResult;

static ParameterDescriptor described(const std::string & d) {
  ParameterDescriptor p;
  p.description = d;
  return p;
}

int main(int argc, char ** argv) {
  rclcpp::init(argc, argv);
  rclcpp::NodeOptions options;
  options.parameter_event_publisher_options(rclcpp::PublisherOptions());
  auto node = std::make_shared<rclcpp::Node>("emela_tune", options);
  auto check = node->add_on_set_parameters_callback([](const std::vector<rclcpp::Parameter> & ps) {
    SetParametersResult r;
    r.successful = true;
    for (auto & p : ps)
      if (p.get_name() == "speed" && p.get_type() == rclcpp::PARAMETER_DOUBLE && p.as_double() == 0.0) {
        r.successful = false;
        r.reason = "speed must not be 0";
      }
    return r;
  });
  auto robot = described("Robot name");
  robot.read_only = true;
  node->declare_parameter("robot", "r0", robot);
  auto speed = described("Forward speed in m/s");
  FloatingPointRange fr;
  fr.from_value = 0.0; fr.to_value = 2.0; fr.step = 0.1;
  speed.floating_point_range.push_back(fr);
  node->declare_parameter("speed", 0.3, speed);
  auto count = described("Laps");
  IntegerRange ir;
  ir.from_value = 0; ir.to_value = 10; ir.step = 2;
  count.integer_range.push_back(ir);
  node->declare_parameter("count", 4, count);
  node->declare_parameter("enabled", true);
  auto gains = described("Each gain, 0 to 2");
  FloatingPointRange gr;
  gr.from_value = 0.0; gr.to_value = 2.0; gr.step = 0.0;
  gains.floating_point_range.push_back(gr);
  node->declare_parameter("gains", std::vector<double>{1.0, 0.0, 0.1}, gains);
  rclcpp::spin(node);
  rclcpp::shutdown();
}
