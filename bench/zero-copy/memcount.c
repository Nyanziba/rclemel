// LD_PRELOAD: count memcpy/memmove calls of at least ZC15_MIN bytes; print at exit.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <execinfo.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
static atomic_long big_calls, big_bytes;
static size_t min_bytes = 1 << 30;
static void *(*real_memcpy)(void *, const void *, size_t);
static void *(*real_memmove)(void *, const void *, size_t);
__attribute__((constructor)) static void init(void) {
  real_memcpy = dlsym(RTLD_NEXT, "memcpy");
  real_memmove = dlsym(RTLD_NEXT, "memmove");
  const char *m = getenv("ZC15_MIN");
  if (m) min_bytes = strtoul(m, NULL, 10);
}
static atomic_int bt_left = -1;
static void note(size_t n) {
  if (n >= min_bytes && atomic_load(&bt_left) == -1) atomic_store(&bt_left, getenv("ZC15_BT") ? atoi(getenv("ZC15_BT")) : 0);
  if (n >= min_bytes && atomic_load(&bt_left) > 0) {
    void *f[16]; int k = backtrace(f, 16);
    Dl_info di; char line[2048]; int o = 0;
    if (k > 3 && dladdr(f[3], &di) && di.dli_fname && strstr(di.dli_fname, "zc15_bench")) goto done;
    atomic_fetch_sub(&bt_left, 1);
    o += snprintf(line + o, sizeof line - o, "BT n=%zu:", n);
    for (int i = 3; i < k && i < 12 && o < 1900; i++)
      if (dladdr(f[i], &di)) o += snprintf(line + o, sizeof line - o, " <%s:%s>", di.dli_fname ? strrchr(di.dli_fname, '/') ? strrchr(di.dli_fname, '/') + 1 : di.dli_fname : "?", di.dli_sname ? di.dli_sname : "?");
    fprintf(stderr, "%s\n", line);
  }
done:
  if (n >= min_bytes) { atomic_fetch_add(&big_calls, 1); atomic_fetch_add(&big_bytes, (long)n); }
}
void *memcpy(void *d, const void *s, size_t n) {
  note(n);
  if (!real_memcpy) { char *dd = d; const char *ss = s; for (size_t i = 0; i < n; i++) dd[i] = ss[i]; return d; }
  return real_memcpy(d, s, n);
}
void *memmove(void *d, const void *s, size_t n) {
  note(n);
  if (!real_memmove) { char *dd = d; const char *ss = s; if (dd < ss) for (size_t i = 0; i < n; i++) dd[i] = ss[i]; else for (size_t i = n; i-- > 0;) dd[i] = ss[i]; return d; }
  return real_memmove(d, s, n);
}
void *__memcpy_chk(void *d, const void *s, size_t n, size_t dn) { (void)dn; return memcpy(d, s, n); }
void *__memmove_chk(void *d, const void *s, size_t n, size_t dn) { (void)dn; return memmove(d, s, n); }
void *mempcpy(void *d, const void *s, size_t n) { return (char *)memcpy(d, s, n) + n; }
void *__mempcpy_chk(void *d, const void *s, size_t n, size_t dn) { (void)dn; return mempcpy(d, s, n); }
__attribute__((destructor)) static void fini(void) {
  fprintf(stderr, "memcount pid %d: %ld calls >= %zu B, %ld B\n", getpid(), atomic_load(&big_calls), min_bytes, atomic_load(&big_bytes));
}
