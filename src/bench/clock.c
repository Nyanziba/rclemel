#include <stdint.h>
#include <stddef.h>
#include <time.h>

/* CLOCK_MONOTONIC, the clock of std::chrono::steady_clock and time.monotonic_ns on Linux, so stamps
 * compare across the benchmark's processes. */
int64_t rclemel_bench_now_ns(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

/* The port of the micro benchmark of `publish` (src/bench/suspend.emel): it reads the bytes' size
 * into a global, so no call can be dropped as unused. */
volatile int64_t rclemel_bench_sunk;

void rclemel_bench_sink(int64_t slot, const uint8_t *data, size_t len) {
  (void)data;
  rclemel_bench_sunk += slot + (int64_t)len;
}
