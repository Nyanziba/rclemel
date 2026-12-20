/* LD_PRELOAD allocation counter for one control period (docs/design/realtime.md).
 *
 * Counts malloc, calloc, realloc, free and the minor page faults between the RT_ALLOC_START-th and
 * the RT_ALLOC_END-th call of rcl_publish or rcl_publish_serialized_message (default 1000 and
 * 6000), split into the thread that publishes and every other thread. On the publishing thread it
 * keeps a backtrace of each allocation (up to RT_SAMPLES) and prints them as `fname+offset`
 * frames, which tools/rt/alloc_report.py symbolizes. The report goes to $RT_ALLOC_OUT (or stderr).
 *
 *   gcc -O2 -shared -fPIC -o alloc_count.so tools/rt/alloc_count.c -ldl
 *   LD_PRELOAD=$PWD/alloc_count.so RT_ALLOC_OUT=alloc.txt target/emela/native/main rt_loop
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <execinfo.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#define RT_SAMPLES 20000
#define RT_DEPTH 10

typedef struct counts {
  atomic_long malloc_n, calloc_n, realloc_n, free_n, bytes;
} counts;

static void *(*real_malloc)(size_t);
static void *(*real_calloc)(size_t, size_t);
static void *(*real_realloc)(void *, size_t);
static void (*real_free)(void *);
static int (*real_publish)(const void *, const void *, void *);
static int (*real_publish_serialized)(const void *, const void *, void *);

/* dlsym itself may call calloc before real_calloc is known. */
static char boot[8192];
static size_t boot_used;

static atomic_long publishes;
static long start_at = 1000, end_at = 6000;
static atomic_int window;
static atomic_long pub_tid;
static counts on_pub, on_others;
static struct rusage ru_start, ru_end;
static void *samples[RT_SAMPLES][RT_DEPTH];
static int sample_depth[RT_SAMPLES];
static atomic_long nsamples;
static __thread long my_tid;
static __thread int busy;

static long tid(void) {
  if (!my_tid) my_tid = syscall(SYS_gettid);
  return my_tid;
}

static void resolve(void) {
  static int resolving;
  if (real_free || resolving) return;
  resolving = 1;
  real_calloc = dlsym(RTLD_NEXT, "calloc");
  real_malloc = dlsym(RTLD_NEXT, "malloc");
  real_realloc = dlsym(RTLD_NEXT, "realloc");
  real_free = dlsym(RTLD_NEXT, "free");
  resolving = 0;
}

static bool from_boot(const void *p) { return (const char *)p >= boot && (const char *)p < boot + sizeof boot; }

static void count(int kind, size_t n) {
  if (!atomic_load_explicit(&window, memory_order_relaxed) || busy) return;
  bool mine = tid() == atomic_load_explicit(&pub_tid, memory_order_relaxed);
  counts *c = mine ? &on_pub : &on_others;
  if (kind == 0) atomic_fetch_add(&c->malloc_n, 1);
  if (kind == 1) atomic_fetch_add(&c->calloc_n, 1);
  if (kind == 2) atomic_fetch_add(&c->realloc_n, 1);
  if (kind == 3) atomic_fetch_add(&c->free_n, 1);
  if (kind != 3) atomic_fetch_add(&c->bytes, (long)n);
  if (!mine || kind == 3) return;
  long i = atomic_fetch_add(&nsamples, 1);
  if (i >= RT_SAMPLES) return;
  busy = 1;
  sample_depth[i] = backtrace(samples[i], RT_DEPTH);
  busy = 0;
}

void *malloc(size_t n) {
  resolve();
  count(0, n);
  return real_malloc(n);
}

void *calloc(size_t k, size_t n) {
  resolve();
  if (!real_calloc) {
    if (boot_used + k * n > sizeof boot) return NULL;
    void *p = boot + boot_used;
    boot_used += (k * n + 15) & ~(size_t)15;
    return p;
  }
  count(1, k * n);
  return real_calloc(k, n);
}

void *realloc(void *p, size_t n) {
  resolve();
  count(2, n);
  if (from_boot(p)) {
    void *q = real_malloc(n);
    if (q) memcpy(q, p, n < (size_t)(boot + sizeof boot - (char *)p) ? n : (size_t)(boot + sizeof boot - (char *)p));
    return q;
  }
  return real_realloc(p, n);
}

void free(void *p) {
  if (from_boot(p)) return;
  resolve();
  if (p) count(3, 0);
  real_free(p);
}

static void at_publish(void) {
  long n = atomic_fetch_add(&publishes, 1) + 1;
  if (n == start_at) {
    atomic_store(&pub_tid, tid());
    getrusage(RUSAGE_THREAD, &ru_start);
    atomic_store(&window, 1);
  } else if (n == end_at) {
    atomic_store(&window, 0);
    getrusage(RUSAGE_THREAD, &ru_end);
  }
}

int rcl_publish(const void *pub, const void *msg, void *alloc) {
  if (!real_publish) real_publish = dlsym(RTLD_NEXT, "rcl_publish");
  at_publish();
  return real_publish(pub, msg, alloc);
}

int rcl_publish_serialized_message(const void *pub, const void *msg, void *alloc) {
  if (!real_publish_serialized)
    real_publish_serialized = dlsym(RTLD_NEXT, "rcl_publish_serialized_message");
  at_publish();
  return real_publish_serialized(pub, msg, alloc);
}

static void print_counts(FILE *f, const char *who, counts *c, double periods) {
  fprintf(f, "%s per period: malloc %.2f calloc %.2f realloc %.2f free %.2f bytes %.1f\n", who,
          atomic_load(&c->malloc_n) / periods, atomic_load(&c->calloc_n) / periods,
          atomic_load(&c->realloc_n) / periods, atomic_load(&c->free_n) / periods,
          atomic_load(&c->bytes) / periods);
}

__attribute__((destructor)) static void report(void) {
  atomic_store(&window, 0);
  busy = 1;
  const char *path = getenv("RT_ALLOC_OUT");
  FILE *f = path ? fopen(path, "w") : stderr;
  if (!f) return;
  long n = atomic_load(&publishes);
  fprintf(f, "publishes %ld window %ld..%ld\n", n, start_at, end_at);
  if (n < end_at) {
    fprintf(f, "window not reached\n");
    if (f != stderr) fclose(f);
    return;
  }
  double periods = (double)(end_at - start_at);
  print_counts(f, "publishing thread", &on_pub, periods);
  print_counts(f, "other threads", &on_others, periods);
  fprintf(f, "publishing thread minor faults per period: %.3f\n",
          (ru_end.ru_minflt - ru_start.ru_minflt) / periods);
  long ns = atomic_load(&nsamples);
  if (ns > RT_SAMPLES) ns = RT_SAMPLES;
  fprintf(f, "samples %ld\n", ns);
  for (long i = 0; i < ns; i++) {
    fprintf(f, "S");
    for (int d = 1; d < sample_depth[i]; d++) {
      Dl_info info;
      if (dladdr(samples[i][d], &info) && info.dli_fname)
        fprintf(f, " %s+0x%lx", info.dli_fname,
                (unsigned long)((char *)samples[i][d] - (char *)info.dli_fbase));
      else
        fprintf(f, " ?+%p", samples[i][d]);
    }
    fprintf(f, "\n");
  }
  if (f != stderr) fclose(f);
}

__attribute__((constructor)) static void init(void) {
  resolve();
  const char *s = getenv("RT_ALLOC_START"), *e = getenv("RT_ALLOC_END");
  if (s) start_at = atol(s);
  if (e) end_at = atol(e);
  void *warm[2];
  busy = 1;
  backtrace(warm, 2); /* loads libgcc_s now, outside the window */
  busy = 0;
}
