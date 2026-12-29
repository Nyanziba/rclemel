/* The monotonic clock for Rcl.Timing. */
#include <stdint.h>
#include <time.h>

int64_t rclem_steady_ns(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}
