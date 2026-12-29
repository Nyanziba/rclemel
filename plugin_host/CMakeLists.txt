cmake_minimum_required(VERSION 3.16)
project(rclemel_plugin_host CXX)

set(CMAKE_CXX_STANDARD 17)
find_package(ament_cmake REQUIRED)
find_package(geometry_msgs REQUIRED)
find_package(nav_msgs REQUIRED)
find_package(pluginlib REQUIRED)
find_package(rclcpp REQUIRED)

add_library(emela_controller SHARED src/emela_library.cpp src/emela_controller.cpp)
target_include_directories(emela_controller PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>)
target_compile_options(emela_controller PRIVATE -Wall -Wextra)
target_link_libraries(emela_controller PUBLIC
  ${geometry_msgs_TARGETS} ${nav_msgs_TARGETS} pluginlib::pluginlib rclcpp::rclcpp dl)
# The library holds the thread that calls the Emela runtime, which outlives every instance.
target_link_options(emela_controller PRIVATE -Wl,-z,nodelete)
pluginlib_export_plugin_description_file(rclemel_plugin_host plugins.xml)

add_executable(emela_plugin_host src/host.cpp)
target_compile_options(emela_plugin_host PRIVATE -Wall -Wextra)
target_include_directories(emela_plugin_host PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(emela_plugin_host
  ${geometry_msgs_TARGETS} ${nav_msgs_TARGETS} pluginlib::pluginlib rclcpp::rclcpp dl)

install(TARGETS emela_controller emela_plugin_host
  LIBRARY DESTINATION lib RUNTIME DESTINATION lib/${PROJECT_NAME})
install(DIRECTORY include/ DESTINATION include)
ament_package()
