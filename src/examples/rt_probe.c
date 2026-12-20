/* rt_loop's recorder: one row per tick (due, ran, publish returned; CLOCK_MONOTONIC ns, the clock
 * of rcl's steady timers) in a static table, written to $RCLEM_RT_OUT at exit so that recording
 * neither allocates nor does I/O inside the loop. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define RT_CAP 65536

static int64_t rt_rows[RT_CAP][3];
static size_t rt_len;

static void rt_dump(void) {
  const char *path = getenv("RCLEM_RT_OUT");
  if (!path || rt_len == 0) return;
  FILE *f = fopen(path, "w");
  if (!f) return;
  for (size_t i = 0; i < rt_len; i++)
    fprintf(f, "%lld %lld %lld\n", (long long)rt_rows[i][0], (long long)rt_rows[i][1],
            (long long)rt_rows[i][2]);
  fclose(f);
}

void rclem_rt_record(int64_t expected_ns, int64_t actual_ns) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  if (rt_len == 0) atexit(rt_dump);
  if (rt_len == RT_CAP) return;
  rt_rows[rt_len][0] = expected_ns;
  rt_rows[rt_len][1] = actual_ns;
  rt_rows[rt_len][2] = (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
  rt_len++;
}
