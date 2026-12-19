#include "rclemel_plugin_host/emela_library.hpp"

#include <dlfcn.h>
#include <limits.h>
#include <stdlib.h>

#include <cstdlib>
#include <future>
#include <map>
#include <stdexcept>

namespace rclemel_plugin_host
{

std::shared_ptr<EmelaLibrary> EmelaLibrary::open(const std::string & path)
{
  // Never emptied: the runtime binds to the thread of its first export call (em_start), so the
  // library and its thread live as long as the process, across every configure and cleanup.
  static std::mutex registry_mutex;
  static auto & registry = *new std::map<std::string, std::shared_ptr<EmelaLibrary>>();

  char resolved[PATH_MAX];
  if (!realpath(path.c_str(), resolved)) {
    throw std::runtime_error("no Emela library at " + path);
  }
  std::lock_guard<std::mutex> lock(registry_mutex);
  if (auto & live = registry[resolved]) {
    return live;
  }
  // RTLD_NODELETE: the Emela runtime has no teardown, so the code stays mapped for the process.
  void * handle = dlopen(resolved, RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE);
  if (!handle) {
    throw std::runtime_error(std::string("dlopen: ") + dlerror());
  }
  auto compute = reinterpret_cast<ComputeFn>(dlsym(handle, "rclemel_compute"));
  if (!compute) {
    dlclose(handle);
    throw std::runtime_error(std::string(resolved) + " has no rclemel_compute");
  }
  std::shared_ptr<EmelaLibrary> library(new EmelaLibrary(compute));
  library->thread_.detach();
  registry[resolved] = library;
  return library;
}

EmelaLibrary::EmelaLibrary(ComputeFn compute)
: compute_(compute), thread_(&EmelaLibrary::run, this) {}

Cdr EmelaLibrary::compute(const Cdr & a, const Cdr & b)
{
  auto job = std::make_shared<std::packaged_task<Cdr()>>([&] {
      Bytes r = compute_(a.data(), a.size(), b.data(), b.size());
      Cdr reply(r.data, r.data + r.len);
      free(r.data);
      return reply;
    });
  auto reply = job->get_future();
  {
    std::lock_guard<std::mutex> lock(mutex_);
    jobs_.emplace_back([job] {(*job)();});
  }
  ready_.notify_one();
  return reply.get();
}

// Every export call of this library happens here, so the runtime sees one thread and one launch
// at a time, the only case spec 16.7.6 defines.
void EmelaLibrary::run()
{
  for (;;) {
    std::function<void()> job;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      ready_.wait(lock, [this] {return !jobs_.empty();});
      job = std::move(jobs_.front());
      jobs_.pop_front();
    }
    job();
  }
}

}  // namespace rclemel_plugin_host
