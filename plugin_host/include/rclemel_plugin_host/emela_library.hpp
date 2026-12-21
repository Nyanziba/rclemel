// An Emela program built as a shared library, and the one thread that calls its exports.
#pragma once

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace rclemel_plugin_host
{

using Cdr = std::vector<uint8_t>;

class EmelaLibrary
{
public:
  // The library at `path`, loaded once per process and kept until it exits: every plugin instance
  // that names the same file shares one Emela runtime, so it must share the thread that calls it.
  // Throws
  // std::runtime_error when the file does not load or has no `rclemel_compute`.
  static std::shared_ptr<EmelaLibrary> open(const std::string & path);

  EmelaLibrary(const EmelaLibrary &) = delete;
  EmelaLibrary & operator=(const EmelaLibrary &) = delete;

  // The reply of `rclemel_compute(a, b)` (src/rcl/plugin.emel). Safe from any thread: the call
  // runs on this library's own thread, one at a time.
  Cdr compute(const Cdr & a, const Cdr & b);

private:
  struct Bytes
  {
    uint8_t * data;
    size_t len;
  };
  using ComputeFn = Bytes (*)(const uint8_t *, size_t, const uint8_t *, size_t);

  explicit EmelaLibrary(ComputeFn compute);
  void run();

  ComputeFn compute_;
  std::mutex mutex_;
  std::condition_variable ready_;
  std::deque<std::function<void()>> jobs_;
  std::thread thread_;
};

}  // namespace rclemel_plugin_host
