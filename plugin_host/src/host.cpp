// emela_plugin_host <library.so> check|bench|race
//
//   check  loads EmelaController through pluginlib and checks its commands, from the main thread,
//          from another thread, from two threads at once, and with two libraries at once
//   bench  the time of one call: through the plugin, and of the bare export, by path length
//   race   two threads call the bare export with no lock (what EmelaLibrary prevents); prints
//          how many replies were wrong, if the process survives
#include <dlfcn.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "pluginlib/class_loader.hpp"
#include "rclcpp/serialization.hpp"
#include "rclcpp/serialized_message.hpp"
#include "rclemel_plugin_host/controller.hpp"

using geometry_msgs::msg::PoseStamped;
using geometry_msgs::msg::TwistStamped;
using nav_msgs::msg::Path;
using rclemel_plugin_host::Controller;
using Clock = std::chrono::steady_clock;

namespace
{

int failures = 0;

void check(const std::string & what, bool ok)
{
  std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
  failures += !ok;
}

PoseStamped at(double x, double y)
{
  PoseStamped p;
  p.header.frame_id = "map";
  p.pose.position.x = x;
  p.pose.position.y = y;
  p.pose.orientation.w = 1.0;
  return p;
}

// n poses from the origin, (dx, dy) apart.
Path line(int n, double dx, double dy)
{
  Path path;
  path.header.frame_id = "map";
  for (int i = 0; i < n; i++) {
    path.poses.push_back(at(i * dx, i * dy));
  }
  return path;
}

std::string show(const TwistStamped & t)
{
  return "v " + std::to_string(t.twist.linear.x) + ", w " + std::to_string(t.twist.angular.z);
}

pluginlib::ClassLoader<Controller> & loader()
{
  static pluginlib::ClassLoader<Controller> l("rclemel_plugin_host", "rclemel_plugin_host::Controller");
  return l;
}

std::shared_ptr<Controller> controller(const std::string & library)
{
  auto c = loader().createSharedInstance("rclemel_plugin_host::EmelaController");
  c->configure(library);
  return c;
}

// How many of `calls` commands differ from `want`.
int wrong_of(
  Controller & c, const PoseStamped & pose, const Path & plan, const TwistStamped & want, int calls)
{
  int wrong = 0;
  for (int i = 0; i < calls; i++) {
    wrong += c.computeVelocityCommands(pose, plan).twist != want.twist;
  }
  return wrong;
}

int run_check(const std::string & library)
{
  const auto origin = at(0.0, 0.0);
  const auto ahead = line(20, 0.1, 0.0), to_left = line(20, 0.1, 0.1);
  auto first = controller(library);
  auto second = controller(library);

  TwistStamped s = first->computeVelocityCommands(origin, ahead);
  check("a straight plan: forward, no turn (" + show(s) + ")",
    s.twist.linear.x == 0.5 && s.twist.angular.z == 0.0 && s.header.frame_id == "map");
  TwistStamped l = first->computeVelocityCommands(origin, to_left);
  check("a plan to the left: forward, turning left (" + show(l) + ")",
    l.twist.linear.x == 0.5 && l.twist.angular.z > 0.0);

  TwistStamped partway = first->computeVelocityCommands(at(1.0, 0.0), ahead);
  check("partway along the plan: forward, no turn (" + show(partway) + ")",
    partway.twist.linear.x == 0.5 && partway.twist.angular.z == 0.0);

  TwistStamped from_thread;
  std::thread([&] {from_thread = first->computeVelocityCommands(origin, ahead);}).join();
  check("the same command from another thread", from_thread.twist == s.twist);

  const int calls = 2000;
  std::atomic<int> wrong{0};
  std::thread a([&] {wrong += wrong_of(*first, origin, ahead, s, calls);});
  std::thread b([&] {wrong += wrong_of(*second, origin, to_left, l, calls);});
  a.join();
  b.join();
  check("two threads, two instances of one library (calls take turns), " +
    std::to_string(calls) + " calls each: " + std::to_string(wrong.load()) + " wrong", wrong == 0);

  auto copy = std::filesystem::temp_directory_path() /
    ("rclemel_plugin_host_copy_" + std::to_string(getpid()) + ".so");
  std::filesystem::copy_file(library, copy, std::filesystem::copy_options::overwrite_existing);
  auto other = controller(copy.string());
  std::filesystem::remove(copy);
  wrong = 0;
  std::thread c([&] {wrong += wrong_of(*first, origin, ahead, s, calls);});
  std::thread d([&] {wrong += wrong_of(*other, origin, to_left, l, calls);});
  c.join();
  d.join();
  check("two copies of the library (two runtimes, in parallel), " + std::to_string(calls) +
    " calls each: " + std::to_string(wrong.load()) + " wrong", wrong == 0);

  first.reset();
  second.reset();
  other.reset();
  auto again = controller(library);
  TwistStamped after;
  std::thread([&] {after = again->computeVelocityCommands(origin, ahead);}).join();
  check("after every instance is gone, a new one computes the same command", after.twist == s.twist);

  bool refused = false;
  try {
    controller("/nonexistent/librclemel.so");
  } catch (const std::runtime_error & e) {
    refused = std::strstr(e.what(), "no Emela library") != nullptr;
  }
  check("a missing library is an exception, not a crash", refused);

  std::printf(failures ? "some checks failed\n" : "all checks passed\n");
  return failures ? 1 : 0;
}

struct Bytes
{
  uint8_t * data;
  size_t len;
};
using ComputeFn = Bytes (*)(const uint8_t *, size_t, const uint8_t *, size_t);

ComputeFn bare_export(const std::string & library)
{
  void * h = dlopen(library.c_str(), RTLD_NOW | RTLD_LOCAL);
  auto f = h ? reinterpret_cast<ComputeFn>(dlsym(h, "rclemel_compute")) : nullptr;
  if (!f) {
    std::fprintf(stderr, "cannot load rclemel_compute from %s\n", library.c_str());
    std::exit(2);
  }
  return f;
}

template<typename T>
std::vector<uint8_t> cdr(const T & message)
{
  rclcpp::SerializedMessage out;
  rclcpp::Serialization<T>().serialize_message(&message, &out);
  const auto & raw = out.get_rcl_serialized_message();
  return {raw.buffer, raw.buffer + raw.buffer_length};
}

std::vector<uint8_t> call(ComputeFn f, const std::vector<uint8_t> & a, const std::vector<uint8_t> & b)
{
  Bytes r = f(a.data(), a.size(), b.data(), b.size());
  std::vector<uint8_t> reply(r.data, r.data + r.len);
  std::free(r.data);
  return reply;
}

void report(const char * what, int n, std::vector<double> & us)
{
  std::sort(us.begin(), us.end());
  std::printf("%-8s path %5d: p50 %8.1f us  p99 %8.1f us  max %8.1f us  (%zu calls)\n", what, n,
    us[us.size() / 2], us[us.size() * 99 / 100], us.back(), us.size());
}

template<typename F>
std::vector<double> timed(int calls, F && f)
{
  std::vector<double> us;
  for (int i = 0; i < calls; i++) {
    auto t0 = Clock::now();
    f();
    us.push_back(std::chrono::duration<double, std::micro>(Clock::now() - t0).count());
  }
  return us;
}

long rss_kb()
{
  FILE * f = std::fopen("/proc/self/status", "r");
  char line[256];
  long kb = -1;
  while (f && std::fgets(line, sizeof line, f)) {
    if (std::sscanf(line, "VmRSS: %ld", &kb) == 1) {break;}
  }
  if (f) {std::fclose(f);}
  return kb;
}

// The bare export runs on a copy of the library, so its runtime is not the one the plugin's
// thread owns.
int run_bench(const std::string & library)
{
  auto copy = std::filesystem::temp_directory_path() /
    ("rclemel_plugin_host_bench_" + std::to_string(getpid()) + ".so");
  std::filesystem::copy_file(library, copy, std::filesystem::copy_options::overwrite_existing);
  ComputeFn bare = bare_export(copy.string());
  std::filesystem::remove(copy);
  const auto origin = at(0.0, 0.0);
  auto pose = cdr(origin);
  auto t0 = Clock::now();
  call(bare, {}, {});
  std::printf("first call (starts the runtime): %.1f us\n",
    std::chrono::duration<double, std::micro>(Clock::now() - t0).count());
  auto empty_us = timed(2000, [&] {call(bare, {}, {});});
  auto plugin = controller(library);
  report("launch", 0, empty_us);
  for (int n : {10, 100, 1000}) {
    auto plan = line(n, 0.01, 0.0);
    auto path = cdr(plan);
    int calls = n == 1000 ? 300 : 2000;
    auto bare_us = timed(calls, [&] {call(bare, pose, path);});
    auto plugin_us = timed(calls, [&] {plugin->computeVelocityCommands(origin, plan);});
    report("export", n, bare_us);
    report("plugin", n, plugin_us);
  }
  auto path = cdr(line(10, 0.01, 0.0));
  auto want = call(bare, pose, path);
  long before = rss_kb();
  int wrong = 0;
  for (int i = 0; i < 100000; i++) {
    wrong += call(bare, pose, path) != want;
  }
  std::printf("100000 calls (path 10): RSS %ld kB -> %ld kB, %d wrong replies\n", before, rss_kb(),
    wrong);
  return 0;
}

int run_race(const std::string & library)
{
  ComputeFn bare = bare_export(library);
  auto pose = cdr(at(0.0, 0.0));
  auto straight = cdr(line(20, 0.1, 0.0));
  auto left = cdr(line(20, 0.1, 0.1));
  auto want_straight = call(bare, pose, straight);
  auto want_left = call(bare, pose, left);
  const int calls = 20000;
  std::atomic<int> wrong{0};
  std::thread a([&] {
      for (int i = 0; i < calls; i++) {wrong += call(bare, pose, straight) != want_straight;}
    });
  std::thread b([&] {
      for (int i = 0; i < calls; i++) {wrong += call(bare, pose, left) != want_left;}
    });
  a.join();
  b.join();
  std::printf("race: survived %d unlocked calls per thread, %d wrong replies\n", calls, wrong.load());
  return 0;
}

}  // namespace

int main(int argc, char ** argv)
{
  if (argc != 3) {
    std::fprintf(stderr, "usage: emela_plugin_host <library.so> check|bench|race\n");
    return 2;
  }
  std::string library = argv[1], mode = argv[2];
  if (mode == "check") {return run_check(library);}
  if (mode == "bench") {return run_bench(library);}
  if (mode == "race") {return run_race(library);}
  std::fprintf(stderr, "unknown mode %s\n", mode.c_str());
  return 2;
}
