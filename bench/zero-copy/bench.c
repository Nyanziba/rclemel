// rclemel #15: serialized vs loaned publish/take of zc15_msgs/msg/BlobN.
// usage: zc15_bench pub|sub <type> <mode> <count> [hz]
//   mode ser   : publish a CDR buffer with rcl_publish_serialized_message (rclemel today);
//                take with rcl_take_serialized_message, then one memcpy (em_from_host_bytes)
//   mode typed : rcl_publish / rcl_take of the C struct (no loan)
//   mode loan  : borrow, memcpy the payload in (Emela Bytes -> loan), publish loaned;
//                take_loaned, memcpy the payload out (loan -> one Bytes), return the loan
//   mode view  : as loan, but the subscriber checks the payload in place (no copy out)
// Message layout: int64 stamp, uint8[N] data. Latency = sub done - stamp before the fill, ns.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#define KEEP(p) __asm__ volatile("" : : "g"(p) : "memory")

#include <rcl/error_handling.h>
#include <rcl/rcl.h>
#include <rmw/rmw.h>
#include <rmw/serialized_message.h>
#include <rosidl_typesupport_introspection_c/message_introspection.h>

#define CHECK(x)                                                                               \
  do {                                                                                         \
    rcl_ret_t r_ = (x);                                                                        \
    if (r_ != RCL_RET_OK) {                                                                    \
      fprintf(stderr, "%s:%d %s -> %d %s\n", __FILE__, __LINE__, #x, (int)r_,                  \
              rcl_get_error_string().str);                                                     \
      exit(2);                                                                                 \
    }                                                                                          \
  } while (0)

static int64_t now_ns(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

typedef const rosidl_message_type_support_t *(*get_fn)(void);
static const rosidl_message_type_support_t *ts(const char *type, const char *lib_sfx) {
  char pkg[128], name[128], lib[512], sym[512];
  sscanf(type, "%127[^/]/msg/%127s", pkg, name);
  snprintf(lib, sizeof lib, "lib%s__%s.so", pkg, lib_sfx);
  snprintf(sym, sizeof sym, "%s__get_message_type_support_handle__%s__msg__%s", lib_sfx, pkg, name);
  void *dl = dlopen(lib, RTLD_NOW | RTLD_GLOBAL);
  if (!dl) { fprintf(stderr, "dlopen %s: %s\n", lib, dlerror()); exit(1); }
  get_fn f = (get_fn)dlsym(dl, sym);
  if (!f) { fprintf(stderr, "dlsym %s\n", sym); exit(1); }
  return f();
}

/* Every 4093rd payload byte and the last one: catches a torn or overwritten sample. */
static int payload_ok(const uint8_t *data, size_t n) {
  for (size_t i = 0; i < n; i += 4093)
    if (data[i] != (uint8_t)(i * 31)) return 0;
  return data[n - 1] == (uint8_t)((n - 1) * 31);
}

static int cmp(const void *a, const void *b) {
  int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
  return (x > y) - (x < y);
}
static void report(const char *what, int64_t *v, int n) {
  if (n == 0) { printf("%s n=0\n", what); return; }
  qsort(v, n, sizeof *v, cmp);
  printf("%s n=%d min=%.1f p50=%.1f p90=%.1f p99=%.1f max=%.1f us\n", what, n, v[0] / 1e3,
         v[n / 2] / 1e3, v[n * 9 / 10] / 1e3, v[n * 99 / 100] / 1e3, v[n - 1] / 1e3);
}

int main(int argc, char **argv) {
  if (argc < 5) { fprintf(stderr, "usage\n"); return 1; }
  int pub_side = strcmp(argv[1], "pub") == 0;
  const char *type = argv[2], *mode = argv[3];
  int count = atoi(argv[4]);
  int hz = argc > 5 ? atoi(argv[5]) : 100;
  const rosidl_message_type_support_t *t = ts(type, "rosidl_typesupport_c");
  const rosidl_typesupport_introspection_c__MessageMembers *mm =
      ts(type, "rosidl_typesupport_introspection_c")->data;
  size_t size = mm->size_of_, n = size - 8;
  int loan = !strcmp(mode, "loan") || !strcmp(mode, "view");

  rcl_context_t ctx = rcl_get_zero_initialized_context();
  rcl_init_options_t io = rcl_get_zero_initialized_init_options();
  CHECK(rcl_init_options_init(&io, rcl_get_default_allocator()));
  CHECK(rcl_init(0, NULL, &io, &ctx));
  rcl_node_t node = rcl_get_zero_initialized_node();
  rcl_node_options_t no = rcl_node_get_default_options();
  CHECK(rcl_node_init(&node, pub_side ? "zc15_pub" : "zc15_sub", "", &ctx, &no));
  rmw_qos_profile_t qos = rmw_qos_profile_default; /* reliable, keep_last 10, volatile */
  rcl_allocator_t a = rcl_get_default_allocator();

  /* The "Emela Bytes": the payload the program already holds, as CDR (header + struct). */
  uint8_t *cdr = malloc(size + 4);
  cdr[0] = 0; cdr[1] = 1; cdr[2] = 0; cdr[3] = 0;
  for (size_t i = 0; i < n; i++) cdr[4 + 8 + i] = (uint8_t)(i * 31);

  if (pub_side) {
    rcl_publisher_t pub = rcl_get_zero_initialized_publisher();
    rcl_publisher_options_t po = rcl_publisher_get_default_options();
    po.qos = qos;
    CHECK(rcl_publisher_init(&pub, &node, t, "zc15_bench", &po));
    printf("pid %d pub %s %s size %zu can_loan %d\n", getpid(), type, mode, size,
           rcl_publisher_can_loan_messages(&pub));
    for (;;) {
      size_t m = 0;
      CHECK(rcl_publisher_get_subscription_count(&pub, &m));
      if (m) break;
      struct timespec w = {0, 10000000};
      nanosleep(&w, NULL);
    }
    struct timespec w = {0, 500000000};
    nanosleep(&w, NULL);
    void *typed = calloc(1, size);
    int64_t *cost = calloc(count, sizeof *cost);
    for (int i = 0; i < count; i++) {
      int64_t t0 = now_ns();
      if (!strcmp(mode, "ser")) {
        memcpy(cdr + 4, &t0, 8);
        rcl_serialized_message_t msg = rmw_get_zero_initialized_serialized_message();
        msg.buffer = cdr;
        msg.buffer_length = msg.buffer_capacity = size + 4;
        msg.allocator = a;
        CHECK(rcl_publish_serialized_message(&pub, &msg, NULL));
      } else if (!strcmp(mode, "typed")) {
        memcpy(typed, cdr + 4, size); /* what a typed path must do: Bytes -> C struct */
        memcpy(typed, &t0, 8);
        CHECK(rcl_publish(&pub, typed, NULL));
      } else {
        void *l = NULL;
        CHECK(rcl_borrow_loaned_message(&pub, t, &l));
        memcpy(l, cdr + 4, size); /* Emela Bytes body -> loan: the one copy */
        memcpy(l, &t0, 8);
        CHECK(rcl_publish_loaned_message(&pub, l, NULL));
      }
      cost[i] = now_ns() - t0;
      struct timespec p = {0, 1000000000 / hz};
      nanosleep(&p, NULL);
    }
    report("pub_cost", cost, count);
    struct timespec e = {1, 0};
    nanosleep(&e, NULL);
    CHECK(rcl_publisher_fini(&pub, &node));
  } else {
    rcl_subscription_t sub = rcl_get_zero_initialized_subscription();
    rcl_subscription_options_t so = rcl_subscription_get_default_options();
    so.qos = qos;
    if (loan) so.disable_loaned_message = false;
    CHECK(rcl_subscription_init(&sub, &node, t, "zc15_bench", &so));
    printf("pid %d sub %s %s size %zu can_loan %d\n", getpid(), type, mode, size,
           rcl_subscription_can_loan_messages(&sub));
    rcl_wait_set_t ws = rcl_get_zero_initialized_wait_set();
    CHECK(rcl_wait_set_init(&ws, 1, 0, 0, 0, 0, 0, &ctx, a));
    void *typed = calloc(1, size);
    mm->init_function(typed, ROSIDL_RUNTIME_C_MSG_INIT_ZERO);
    int64_t *lat = calloc(count, sizeof *lat);
    int got = 0, bad = 0;
    int64_t deadline = now_ns() + (int64_t)60 * 1000000000;
    while (got < count && now_ns() < deadline) {
      CHECK(rcl_wait_set_clear(&ws));
      CHECK(rcl_wait_set_add_subscription(&ws, &sub, NULL));
      rcl_ret_t wr = rcl_wait(&ws, RCL_S_TO_NS(5));
      if (wr == RCL_RET_TIMEOUT) continue;
      for (;;) {
        rmw_message_info_t info = rmw_get_zero_initialized_message_info();
        int64_t stamp;
        int check;
        if (!strcmp(mode, "ser")) {
          rcl_serialized_message_t msg = rmw_get_zero_initialized_serialized_message();
          CHECK(rmw_serialized_message_init(&msg, 0, &a));
          rcl_ret_t r = rcl_take_serialized_message(&sub, &msg, &info, NULL);
          if (r == RCL_RET_SUBSCRIPTION_TAKE_FAILED) { rmw_serialized_message_fini(&msg); break; }
          CHECK(r);
          uint8_t *emela = malloc(msg.buffer_length); /* em_from_host_bytes: em_str_from */
          memcpy(emela, msg.buffer, msg.buffer_length); KEEP(emela);
          rmw_serialized_message_fini(&msg);
          memcpy(&stamp, emela + 4, 8);
          check = payload_ok(emela + 4 + 8, n);
          free(emela);
        } else if (!strcmp(mode, "typed")) {
          rcl_ret_t r = rcl_take(&sub, typed, &info, NULL);
          if (r == RCL_RET_SUBSCRIPTION_TAKE_FAILED) break;
          CHECK(r);
          uint8_t *emela = malloc(size); /* C struct -> Bytes for Emela */
          memcpy(emela, typed, size); KEEP(emela);
          memcpy(&stamp, emela, 8);
          check = payload_ok(emela + 8, n);
          free(emela);
        } else {
          void *l = NULL;
          rcl_ret_t r = rcl_take_loaned_message(&sub, &l, &info, NULL);
          if (r == RCL_RET_SUBSCRIPTION_TAKE_FAILED) break;
          CHECK(r);
          memcpy(&stamp, l, 8);
          if (!strcmp(mode, "loan")) {
            uint8_t *emela = malloc(size); /* loan -> one Bytes (needs em_bytes_new) */
            memcpy(emela, l, size); KEEP(emela);
            check = payload_ok(emela + 8, n);
            free(emela);
          } else {
            check = payload_ok((uint8_t *)l + 8, n);
          }
          CHECK(rcl_return_loaned_message_from_subscription(&sub, l));
        }
        int64_t done = now_ns();
        if (!check) bad++;
        if (got < count) lat[got] = done - stamp;
        got++;
      }
    }
    char what[128];
    snprintf(what, sizeof what, "latency %s %zuB bad=%d", mode, size, bad);
    report(what, lat, got < count ? got : count);
    CHECK(rcl_wait_set_fini(&ws));
    CHECK(rcl_subscription_fini(&sub, &node));
  }
  CHECK(rcl_node_fini(&node));
  CHECK(rcl_shutdown(&ctx));
  return 0;
}
