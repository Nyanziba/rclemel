// The rclcpp side of the benchmark (bench/README.md): the measuring ping, the reference echo nodes,
// the one-way publisher and subscriber, and the publish-path stages. bench/run.py starts it and
// reads the one JSON line each role prints.
//
//   bench ping <size> <rate_hz> <count> <warmup> <drain_ms>   round trips through an echo node
//   bench echo | echo_raw | rcl_echo                          bench/ping -> bench/pong
//   bench pub <size> <rate_hz> <count> <warmup>               bench/oneway; rate 0 is back to back
//   bench sub <size> <count> <warmup> <idle_ms>               latency of each message
//   bench stages <size> <iters>                               serialize, publish, rcl, rmw costs
//   bench sink                                                takes bench/oneway until SIGINT

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <rcl/rcl.h>
#include <rclcpp/rclcpp.hpp>
#include <rclcpp/serialization.hpp>
#include <rmw/rmw.h>
#include <rosidl_runtime_c/message_type_support_struct.h>
#include <std_msgs/msg/u_int8_multi_array.h>
#include <std_msgs/msg/u_int8_multi_array.hpp>

using Msg = std_msgs::msg::UInt8MultiArray;
constexpr const char *TYPE = "std_msgs/msg/UInt8MultiArray";
constexpr size_t STAMP = 16;
constexpr int SETTLE_MS = 2000;
constexpr long FIRST_MS = 30000;  // a subscriber's wait for its first message

static int64_t now_ns() {
  timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return int64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
}

static rclcpp::QoS qos() { return rclcpp::QoS(rclcpp::KeepLast(16)).reliable().durability_volatile(); }

static uint8_t pattern(size_t i) { return uint8_t(i * 131 + 7); }

static void stamp(Msg &m, int64_t seq, int64_t sent) {
  std::memcpy(m.data.data(), &seq, 8);
  std::memcpy(m.data.data() + 8, &sent, 8);
}

static int64_t read_i64(const Msg &m, size_t at) {
  int64_t v;
  std::memcpy(&v, m.data.data() + at, 8);
  return v;
}

static Msg payload(size_t size, bool patterned) {
  Msg m;
  m.data.resize(size);
  for (size_t i = STAMP; i < size; i++) m.data[i] = patterned ? pattern(i) : 0;
  return m;
}

// Whether an echoed message is the one sent: its size, and the pattern at three places.
static bool intact(const Msg &m, size_t size) {
  if (m.data.size() != size) return false;
  for (size_t i : {STAMP, size / 2, size - 1})
    if (i >= STAMP && i < size && m.data[i] != pattern(i)) return false;
  return true;
}

static std::string join(const std::vector<int64_t> &xs) {
  std::ostringstream o;
  for (size_t i = 0; i < xs.size(); i++) o << (i ? "," : "") << xs[i];
  return o.str();
}

static void line(const std::string &s) { std::cout << s << std::endl; }

static long arg(int argc, char **argv, int i) { return i < argc ? std::atol(argv[i]) : -1; }

// Spins `node` on its own thread until the returned handle is destroyed.
struct Spinner {
  rclcpp::executors::SingleThreadedExecutor exec;
  std::thread thread;
  explicit Spinner(rclcpp::Node::SharedPtr node) {
    exec.add_node(node);
    thread = std::thread([this] { exec.spin(); });
  }
  ~Spinner() {
    exec.cancel();
    thread.join();
  }
};

static void pace(int64_t start, long rate, long i) {
  if (rate <= 0) return;
  int64_t due = start + i * (1000000000 / rate);
  int64_t left = due - now_ns();
  if (left > 0) std::this_thread::sleep_for(std::chrono::nanoseconds(left));
}

static int ping(int argc, char **argv) {
  size_t size = arg(argc, argv, 2);
  long rate = arg(argc, argv, 3), count = arg(argc, argv, 4), warmup = arg(argc, argv, 5);
  long drain_ms = arg(argc, argv, 6);
  auto node = std::make_shared<rclcpp::Node>("bench_ping");
  std::vector<int64_t> rtt(count, -1);
  std::atomic<long> received{0}, bad{0}, dup{0};
  std::atomic<int64_t> last_ns{0};
  auto pub = node->create_publisher<Msg>("bench/ping", qos());
  auto sub = node->create_subscription<Msg>("bench/pong", qos(), [&](const Msg &m) {
    int64_t t = now_ns();
    if (!intact(m, size)) {
      bad++;
      return;
    }
    int64_t seq = read_i64(m, 0);
    if (seq < warmup || seq >= warmup + count) return;
    if (rtt[seq - warmup] >= 0) {
      dup++;
      return;
    }
    rtt[seq - warmup] = t - read_i64(m, 8);
    last_ns = t;
    received++;
  });
  Spinner spin(node);
  int64_t deadline = now_ns() + 10000000000LL;
  while ((pub->get_subscription_count() == 0 || sub->get_publisher_count() == 0) && now_ns() < deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  if (pub->get_subscription_count() == 0 || sub->get_publisher_count() == 0) {
    line(R"({"role":"ping","error":"no echo node matched in 10 s"})");
    return 3;
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(500));
  Msg m = payload(size, true);
  int64_t start = now_ns(), begin_ns = 0;
  for (long i = 0; i < warmup + count && rclcpp::ok(); i++) {
    pace(start, rate, i);
    if (i == warmup) {
      line("begin");
      begin_ns = now_ns();
    }
    stamp(m, i, now_ns());
    pub->publish(m);
  }
  line("end");
  int64_t sent_ns = now_ns();
  while (received < count && now_ns() - sent_ns < drain_ms * 1000000LL && rclcpp::ok())
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  std::vector<int64_t> got;
  for (int64_t r : rtt)
    if (r >= 0) got.push_back(r);
  std::ostringstream o;
  o << R"({"role":"ping","size":)" << size << R"(,"rate":)" << rate << R"(,"count":)" << count
    << R"(,"received":)" << received << R"(,"bad":)" << bad << R"(,"dup":)" << dup
    << R"(,"begin_ns":)" << begin_ns << R"(,"last_ns":)" << last_ns << R"(,"rtt_ns":[)" << join(got)
    << "]}";
  line(o.str());
  return 0;
}

static int echo(bool raw) {
  auto node = std::make_shared<rclcpp::Node>("bench_echo");
  if (raw) {
    auto pub = node->create_generic_publisher("bench/pong", TYPE, qos());
    auto sub = node->create_generic_subscription(
      "bench/ping", TYPE, qos(),
      [pub](std::shared_ptr<const rclcpp::SerializedMessage> m) { pub->publish(*m); });
    rclcpp::spin(node);
  } else {
    auto pub = node->create_publisher<Msg>("bench/pong", qos());
    auto sub = node->create_subscription<Msg>("bench/ping", qos(), [pub](const Msg &m) { pub->publish(m); });
    rclcpp::spin(node);
  }
  return 0;
}

static std::atomic<bool> stop_rcl{false};

static int fail(const char *what) {
  std::fprintf(stderr, "rcl_echo: %s: %s\n", what, rcl_get_error_string().str);
  return 1;
}

// The floor of the ladder: rcl's serialized take and publish in a single-threaded rcl_wait loop,
// as the C shim and the C driver do it, with no executor and no codec.
static int rcl_echo(int argc, char **argv) {
  std::signal(SIGINT, [](int) { stop_rcl = true; });
  std::signal(SIGTERM, [](int) { stop_rcl = true; });
  rcl_allocator_t alloc = rcl_get_default_allocator();
  rcl_init_options_t init = rcl_get_zero_initialized_init_options();
  if (rcl_init_options_init(&init, alloc) != RCL_RET_OK) return fail("rcl_init_options_init");
  rcl_context_t ctx = rcl_get_zero_initialized_context();
  if (rcl_init(argc, argv, &init, &ctx) != RCL_RET_OK) return fail("rcl_init");
  rcl_node_t node = rcl_get_zero_initialized_node();
  rcl_node_options_t nopts = rcl_node_get_default_options();
  if (rcl_node_init(&node, "bench_echo", "", &ctx, &nopts) != RCL_RET_OK) return fail("rcl_node_init");
  const rosidl_message_type_support_t *ts = ROSIDL_GET_MSG_TYPE_SUPPORT(std_msgs, msg, UInt8MultiArray);
  rmw_qos_profile_t q = qos().get_rmw_qos_profile();
  rcl_subscription_t sub = rcl_get_zero_initialized_subscription();
  rcl_subscription_options_t sopts = rcl_subscription_get_default_options();
  sopts.qos = q;
  if (rcl_subscription_init(&sub, &node, ts, "bench/ping", &sopts) != RCL_RET_OK)
    return fail("rcl_subscription_init");
  rcl_publisher_t pub = rcl_get_zero_initialized_publisher();
  rcl_publisher_options_t popts = rcl_publisher_get_default_options();
  popts.qos = q;
  if (rcl_publisher_init(&pub, &node, ts, "bench/pong", &popts) != RCL_RET_OK) return fail("rcl_publisher_init");
  rcl_wait_set_t ws = rcl_get_zero_initialized_wait_set();
  if (rcl_wait_set_init(&ws, 1, 0, 0, 0, 0, 0, &ctx, alloc) != RCL_RET_OK) return fail("rcl_wait_set_init");
  rcl_serialized_message_t msg = rmw_get_zero_initialized_serialized_message();
  if (rmw_serialized_message_init(&msg, 0, &alloc) != RMW_RET_OK) return fail("rmw_serialized_message_init");
  while (!stop_rcl) {
    if (rcl_wait_set_clear(&ws) != RCL_RET_OK || rcl_wait_set_add_subscription(&ws, &sub, nullptr) != RCL_RET_OK)
      return fail("rcl_wait_set_add_subscription");
    rcl_ret_t r = rcl_wait(&ws, RCL_MS_TO_NS(100));
    if (r == RCL_RET_TIMEOUT) continue;
    if (r != RCL_RET_OK) return fail("rcl_wait");
    rmw_message_info_t info = rmw_get_zero_initialized_message_info();
    while (rcl_take_serialized_message(&sub, &msg, &info, nullptr) == RCL_RET_OK)
      if (rcl_publish_serialized_message(&pub, &msg, nullptr) != RCL_RET_OK) return fail("rcl_publish");
  }
  bool clean = rmw_serialized_message_fini(&msg) == RMW_RET_OK;
  clean &= rcl_wait_set_fini(&ws) == RCL_RET_OK;
  clean &= rcl_publisher_fini(&pub, &node) == RCL_RET_OK;
  clean &= rcl_subscription_fini(&sub, &node) == RCL_RET_OK;
  clean &= rcl_node_fini(&node) == RCL_RET_OK;
  clean &= rcl_shutdown(&ctx) == RCL_RET_OK;
  clean &= rcl_context_fini(&ctx) == RCL_RET_OK;
  return clean ? 0 : fail("teardown");
}

static int publish(int argc, char **argv) {
  size_t size = arg(argc, argv, 2);
  long rate = arg(argc, argv, 3), count = arg(argc, argv, 4), warmup = arg(argc, argv, 5);
  auto node = std::make_shared<rclcpp::Node>("bench_pub");
  auto pub = node->create_publisher<Msg>("bench/oneway", qos());
  std::this_thread::sleep_for(std::chrono::milliseconds(SETTLE_MS));
  Msg m = payload(size, false);
  int64_t start = now_ns();
  for (long i = 0; i < warmup + count && rclcpp::ok(); i++) {
    pace(start, rate, i);
    if (i == warmup) line("begin");
    stamp(m, i, now_ns());
    pub->publish(m);
  }
  line("end");
  std::this_thread::sleep_for(std::chrono::milliseconds(SETTLE_MS));
  return 0;
}

static int subscribe(int argc, char **argv) {
  size_t size = arg(argc, argv, 2);
  long count = arg(argc, argv, 3), warmup = arg(argc, argv, 4), idle_ms = arg(argc, argv, 5);
  auto node = std::make_shared<rclcpp::Node>("bench_sub");
  std::vector<int64_t> lat;
  lat.reserve(count);
  long bad = 0;
  int64_t max_seq = -1, first_ns = 0, last_ns = 0, heard_ns = now_ns();
  auto sub = node->create_subscription<Msg>("bench/oneway", qos(), [&](const Msg &m) {
    int64_t t = now_ns();
    heard_ns = t;
    if (m.data.size() < STAMP) {
      bad++;
      return;
    }
    int64_t seq = read_i64(m, 0);
    if (seq < warmup) return;
    if (m.data.size() != size) bad++;
    if (lat.empty()) first_ns = t;
    last_ns = t;
    max_seq = std::max(max_seq, seq);
    lat.push_back(t - read_i64(m, 8));
  });
  rclcpp::executors::SingleThreadedExecutor exec;
  exec.add_node(node);
  auto idle = [&] { return (lat.empty() ? FIRST_MS : idle_ms) * 1000000LL; };
  while (rclcpp::ok() && long(lat.size()) < count && now_ns() - heard_ns < idle())
    exec.spin_some(std::chrono::milliseconds(10));
  std::ostringstream o;
  o << R"({"role":"sub","got":)" << lat.size() << R"(,"bad":)" << bad << R"(,"max_seq":)" << max_seq
    << R"(,"first_ns":)" << first_ns << R"(,"last_ns":)" << last_ns << R"(,"lat_ns":[)" << join(lat) << "]}";
  line(o.str());
  return 0;
}

template <class F> static int64_t per_op(long iters, F f) {
  int64_t t0 = now_ns();
  for (long i = 0; i < iters; i++) f(i);
  return (now_ns() - t0) / iters;
}

// The publish path of one message, layer by layer, with a subscriber matched in another process:
// rclcpp's serializer alone, rclcpp's typed publish, rcl's serialized publish, rmw's.
static int stages(int argc, char **argv) {
  size_t size = arg(argc, argv, 2);
  long iters = arg(argc, argv, 3);
  auto node = std::make_shared<rclcpp::Node>("bench_stages");
  auto pub = node->create_publisher<Msg>("bench/oneway", qos());
  std::this_thread::sleep_for(std::chrono::milliseconds(SETTLE_MS));
  Msg m = payload(size, false);
  rclcpp::Serialization<Msg> ser;
  rclcpp::SerializedMessage cdr;
  auto pause = [] { std::this_thread::sleep_for(std::chrono::milliseconds(50)); };
  ser.serialize_message(&m, &cdr);
  rcl_publisher_t *rp = pub->get_publisher_handle().get();
  rmw_publisher_t *wp = rcl_publisher_get_rmw_handle(rp);
  const rcl_serialized_message_t &raw = cdr.get_rcl_serialized_message();
  long failed = 0;
  // Five rounds of the four layers in turn, so drift during the run favours none; the median round.
  constexpr int ROUNDS = 5;
  long n = std::max(1L, iters / ROUNDS);
  std::vector<int64_t> serialize, typed, rcl, rmw;
  for (int r = 0; r < ROUNDS; r++) {
    serialize.push_back(per_op(n, [&](long i) {
      stamp(m, i, 0);
      ser.serialize_message(&m, &cdr);
    }));
    pause();
    typed.push_back(per_op(n, [&](long i) {
      stamp(m, i, 0);
      pub->publish(m);
    }));
    pause();
    rcl.push_back(per_op(n, [&](long) { failed += rcl_publish_serialized_message(rp, &raw, nullptr) != RCL_RET_OK; }));
    pause();
    rmw.push_back(per_op(n, [&](long) { failed += rmw_publish_serialized_message(wp, &raw, nullptr) != RMW_RET_OK; }));
    pause();
  }
  auto median = [](std::vector<int64_t> v) {
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
  };
  int64_t serialize_ns = median(serialize), publish_ns = median(typed), rcl_ns = median(rcl), rmw_ns = median(rmw);
  std::ostringstream o;
  o << R"({"role":"stages","size":)" << size << R"(,"iters":)" << iters << R"(,"cdr_bytes":)"
    << raw.buffer_length << R"(,"serialize_ns":)" << serialize_ns << R"(,"publish_ns":)" << publish_ns
    << R"(,"rcl_publish_ns":)" << rcl_ns << R"(,"rmw_publish_ns":)" << rmw_ns << R"(,"failed":)" << failed
    << "}";
  line(o.str());
  return failed ? 1 : 0;
}

static int sink() {
  auto node = std::make_shared<rclcpp::Node>("bench_sink");
  long n = 0;
  auto sub = node->create_generic_subscription(
    "bench/oneway", TYPE, qos(), [&n](std::shared_ptr<const rclcpp::SerializedMessage>) { n++; });
  rclcpp::spin(node);
  line(R"({"role":"sink","taken":)" + std::to_string(n) + "}");
  return 0;
}

int main(int argc, char **argv) {
  std::string role = argc > 1 ? argv[1] : "";
  if (role == "rcl_echo") return rcl_echo(argc, argv);
  rclcpp::init(argc, argv);
  int code = 2;
  if (role == "ping") code = ping(argc, argv);
  else if (role == "echo") code = echo(false);
  else if (role == "echo_raw") code = echo(true);
  else if (role == "pub") code = publish(argc, argv);
  else if (role == "sub") code = subscribe(argc, argv);
  else if (role == "stages") code = stages(argc, argv);
  else if (role == "sink") code = sink();
  else std::cerr << "usage: bench ping|echo|echo_raw|rcl_echo|pub|sub|stages|sink ..." << std::endl;
  rclcpp::shutdown();
  return code;
}
