/* LD_PRELOAD for `main bench micro` (#48): counts malloc, calloc and realloc calls. The program
 * reads the count through bench_malloc_count, which src/bench/clock.c looks up with dlsym. */
#include <stddef.h>
#include <stdint.h>

extern void *__libc_malloc(size_t);
extern void *__libc_calloc(size_t, size_t);
extern void *__libc_realloc(void *, size_t);

static _Atomic int64_t calls;

void *malloc(size_t n) {
  calls++;
  return __libc_malloc(n);
}

void *calloc(size_t k, size_t n) {
  calls++;
  return __libc_calloc(k, n);
}

void *realloc(void *p, size_t n) {
  calls++;
  return __libc_realloc(p, n);
}

int64_t bench_malloc_count(void) { return calls; }
