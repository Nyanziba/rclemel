cmake_minimum_required(VERSION 3.20)
project(rclemel_bench C CXX)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
set(CMAKE_CXX_STANDARD 17)

find_package(rclcpp REQUIRED)
find_package(rcl REQUIRED)
find_package(rmw REQUIRED)
find_package(std_msgs REQUIRED)

add_executable(bench bench.cpp)
target_compile_options(bench PRIVATE -Wall -Wextra)
target_link_libraries(bench rclcpp::rclcpp rcl::rcl rmw::rmw ${std_msgs_TARGETS})

add_library(malloc_count SHARED malloc_count.c)
