#include <dlfcn.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

/* CLOCK_MONOTONIC, the clock of std::chrono::steady_clock and time.monotonic_ns on Linux, so stamps
 * compare across the benchmark's processes. */
int64_t rclemel_bench_now_ns(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

/* CPU time of the whole process, all threads, as the rclcpp and rclpy programs read it. */
int64_t rclemel_bench_cpu_ns(void) {
  struct timespec t;
  clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
  return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

/* VmRSS of this process in kB, or -1. */
int64_t rclemel_bench_rss_kb(void) {
  FILE *f = fopen("/proc/self/status", "r");
  if (!f) return -1;
  char line[256];
  long kb = -1;
  while (fgets(line, sizeof line, f))
    if (sscanf(line, "VmRSS: %ld", &kb) == 1) break;
  fclose(f);
  return kb;
}

/* malloc, calloc and realloc calls so far, when bench/build/libmalloc_count.so is preloaded, or -1. */
int64_t rclemel_bench_mallocs(void) {
  int64_t (*count)(void) = (int64_t (*)(void))dlsym(RTLD_DEFAULT, "bench_malloc_count");
  return count ? count() : -1;
}

/* The port of the micro benchmark of `publish` (src/bench/suspend.emel). It adds up what it is
 * given, so no call can be dropped as unused, and counts its calls, so a run can check that every
 * publish reached it. */
volatile int64_t rclemel_bench_sunk;
static volatile int64_t sunk_calls;

void rclemel_bench_sink(int64_t slot, const uint8_t *data, size_t len) {
  (void)data;
  rclemel_bench_sunk += slot + (int64_t)len;
  sunk_calls++;
}

int64_t rclemel_bench_sunk_calls(void) { return sunk_calls; }
