#include <stdint.h>
#include <time.h>

/* CLOCK_MONOTONIC, the clock of std::chrono::steady_clock and time.monotonic_ns on Linux, so stamps
 * compare across the benchmark's processes. */
int64_t rclemel_bench_now_ns(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}
