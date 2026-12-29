/* The C side of Bench.Cost (docs/design/perf.md): a float64[] CDR codec over a handle, the floors
 * that time themselves in C, and the boundary and suspension probes. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "emela.h"

typedef struct cost_buf {
  uint8_t *data;
  size_t len, cap;
} cost_buf;

static void need(void *p) {
  if (!p) {
    fprintf(stderr, "cost.c: out of memory\n");
    abort();
  }
}

static int64_t now_ns(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

/* CDR_LE header, uint32 length, 4 bytes of padding so the doubles sit at offset 8 after the header. */
#define F64S_HEAD 12

int64_t rclemel_cost_w_new(int32_t n) {
  cost_buf *b = malloc(sizeof *b);
  need(b);
  b->cap = F64S_HEAD + (size_t)n * 8;
  b->data = malloc(b->cap);
  need(b->data);
  const uint8_t head[F64S_HEAD] = {0, 1, 0, 0, (uint8_t)n, (uint8_t)(n >> 8), (uint8_t)(n >> 16),
                                   (uint8_t)(n >> 24), 0, 0, 0, 0};
  memcpy(b->data, head, F64S_HEAD);
  b->len = F64S_HEAD;
  return (int64_t)(intptr_t)b;
}

int64_t rclemel_cost_w_f64(int64_t w, double x) {
  cost_buf *b = (cost_buf *)(intptr_t)w;
  if (b->len + 8 > b->cap) abort();
  memcpy(b->data + b->len, &x, 8); /* x86-64 is little endian, as CDR_LE */
  b->len += 8;
  return w;
}

em_bytes rclemel_cost_w_finish(int64_t w) {
  cost_buf *b = (cost_buf *)(intptr_t)w;
  em_bytes r = {b->data, b->len};
  free(b);
  return r;
}

/* A copy: a Bytes parameter is only valid during the call. Length -1 when not a float64[]. */
typedef struct cost_reader {
  int32_t n;
  double *xs;
} cost_reader;

int64_t rclemel_cost_r_open(const uint8_t *data, size_t len) {
  cost_reader *r = malloc(sizeof *r);
  need(r);
  r->n = -1;
  r->xs = NULL;
  if (len < 8 || data[0] != 0 || data[1] != 1) return (int64_t)(intptr_t)r;
  uint32_t n = (uint32_t)data[4] | (uint32_t)data[5] << 8 | (uint32_t)data[6] << 16 |
               (uint32_t)data[7] << 24;
  if (len < F64S_HEAD || n > (len - F64S_HEAD) / 8) return (int64_t)(intptr_t)r;
  r->xs = malloc((size_t)n * 8 + 1);
  need(r->xs);
  memcpy(r->xs, data + F64S_HEAD, (size_t)n * 8);
  r->n = (int32_t)n;
  return (int64_t)(intptr_t)r;
}

int32_t rclemel_cost_r_len(int64_t r) { return ((cost_reader *)(intptr_t)r)->n; }

double rclemel_cost_r_f64(int64_t r, int32_t i) { return ((cost_reader *)(intptr_t)r)->xs[i]; }

int32_t rclemel_cost_r_close(int64_t r) {
  cost_reader *c = (cost_reader *)(intptr_t)r;
  free(c->xs);
  free(c);
  return 0;
}

/* Encode a double[n] to CDR and decode it back, `iters` times: ns per round trip. The checksum goes
 * through a volatile so the compiler keeps the work. */
static volatile double cost_sink;

int64_t rclemel_cost_floor_f64(int32_t n, int32_t iters) {
  if (n < 1 || iters < 1) return -1;
  double *xs = malloc((size_t)n * 8 + 1), *back = malloc((size_t)n * 8 + 1);
  need(xs);
  need(back);
  for (int32_t i = 0; i < n; i++) xs[i] = i * 0.5;
  int64_t t0 = now_ns();
  for (int32_t k = 0; k < iters; k++) {
    int64_t w = rclemel_cost_w_new(n);
    for (int32_t i = 0; i < n; i++) rclemel_cost_w_f64(w, xs[i]);
    em_bytes cdr = rclemel_cost_w_finish(w);
    int64_t r = rclemel_cost_r_open(cdr.data, cdr.len);
    memcpy(back, ((cost_reader *)(intptr_t)r)->xs, (size_t)n * 8);
    rclemel_cost_r_close(r);
    free(cdr.data);
    cost_sink += back[n - 1];
  }
  int64_t per = (now_ns() - t0) / (iters > 0 ? iters : 1);
  free(xs);
  free(back);
  return per;
}

/* What rclem_slot_take hands over: a malloc'd buffer the runtime copies and frees. */
em_bytes rclemel_cost_host_bytes(int32_t n) {
  if (n < 1) return (em_bytes){NULL, 0};
  uint8_t *p = malloc(n > 0 ? (size_t)n : 1);
  need(p);
  memset(p, 1, (size_t)n);
  return (em_bytes){p, (size_t)n};
}

int64_t rclemel_cost_floor_take(int32_t n, int32_t iters) {
  if (n < 1 || iters < 1) return -1;
  int64_t t0 = now_ns();
  for (int32_t k = 0; k < iters; k++) {
    em_bytes b = rclemel_cost_host_bytes(n);
    cost_sink += b.data[n - 1];
    free(b.data);
  }
  return (now_ns() - t0) / (iters > 0 ? iters : 1);
}

static void cost_wake(em_task *task, void *ctx) {
  (void)ctx;
  em_complete_int(task, 1);
}

void rclemel_cost_park_after(em_task *task) { em_after(0, task, cost_wake, NULL); }

void rclemel_cost_park_now(em_task *task) { em_complete_int(task, 1); }
