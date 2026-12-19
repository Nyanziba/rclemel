// Can loaned messages be used for a type, and is its CDR body the C struct?
// usage: probe <pkg/msg/Type> [sub_loans 0|1]
#define _GNU_SOURCE
#include <dlfcn.h>
#include <time.h>
#include <rcl/error_handling.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <rcl/rcl.h>
#include <rmw/rmw.h>
#include <rmw/serialized_message.h>
#include <rosidl_runtime_c/message_type_support_struct.h>
#include <rosidl_typesupport_introspection_c/message_introspection.h>

#define CHECK(x)                                                                   \
  do {                                                                             \
    rcl_ret_t r_ = (x);                                                            \
    if (r_ != RCL_RET_OK) {                                                        \
      fprintf(stderr, "%s:%d %s -> %d %s\n", __FILE__, __LINE__, #x, (int)r_,      \
              rcl_get_error_string().str);                                         \
      rcl_reset_error();                                                           \
    }                                                                              \
  } while (0)

typedef const rosidl_message_type_support_t *(*get_fn)(void);

static const rosidl_message_type_support_t *ts(const char *type, const char *lib_sfx,
                                               const char *sym_prefix) {
  char pkg[128], name[128];
  sscanf(type, "%127[^/]/msg/%127s", pkg, name);
  char lib[512], sym[512];
  snprintf(lib, sizeof lib, "lib%s__%s.so", pkg, lib_sfx);
  snprintf(sym, sizeof sym, "%s__get_message_type_support_handle__%s__msg__%s", sym_prefix, pkg,
           name);
  void *dl = dlopen(lib, RTLD_NOW | RTLD_GLOBAL);
  if (!dl) { fprintf(stderr, "dlopen %s: %s\n", lib, dlerror()); exit(1); }
  get_fn f = (get_fn)dlsym(dl, sym);
  if (!f) { fprintf(stderr, "dlsym %s: %s\n", sym, dlerror()); exit(1); }
  return f();
}

int main(int argc, char **argv) {
  const char *type = argc > 1 ? argv[1] : "geometry_msgs/msg/Accel";
  int sub_loans = argc > 2 ? atoi(argv[2]) : 1;
  const rosidl_message_type_support_t *t = ts(type, "rosidl_typesupport_c", "rosidl_typesupport_c");
  const rosidl_message_type_support_t *ti =
      ts(type, "rosidl_typesupport_introspection_c", "rosidl_typesupport_introspection_c");
  const rosidl_typesupport_introspection_c__MessageMembers *mm = ti->data;
  printf("type %s sizeof %zu\n", type, mm->size_of_);

  rcl_context_t ctx = rcl_get_zero_initialized_context();
  rcl_init_options_t io = rcl_get_zero_initialized_init_options();
  CHECK(rcl_init_options_init(&io, rcl_get_default_allocator()));
  CHECK(rcl_init(0, NULL, &io, &ctx));
  rcl_node_t node = rcl_get_zero_initialized_node();
  rcl_node_options_t no = rcl_node_get_default_options();
  CHECK(rcl_node_init(&node, "zc15_probe", "", &ctx, &no));

  rcl_publisher_t pub = rcl_get_zero_initialized_publisher();
  rcl_publisher_options_t po = rcl_publisher_get_default_options();
  printf("publisher disable_loaned_message default %d\n", po.disable_loaned_message);
  CHECK(rcl_publisher_init(&pub, &node, t, "zc15_probe", &po));
  rcl_subscription_t sub = rcl_get_zero_initialized_subscription();
  rcl_subscription_options_t so = rcl_subscription_get_default_options();
  printf("subscription disable_loaned_message default %d\n", so.disable_loaned_message);
  if (sub_loans) so.disable_loaned_message = false;
  CHECK(rcl_subscription_init(&sub, &node, t, "zc15_probe", &so));
  printf("can_loan publisher %d subscription %d\n", rcl_publisher_can_loan_messages(&pub),
         rcl_subscription_can_loan_messages(&sub));

  // Layout check: rmw_serialize of a patterned struct, minus 4 header bytes, vs the struct.
  void *m = calloc(1, mm->size_of_);
  mm->init_function(m, ROSIDL_RUNTIME_C_MSG_INIT_ZERO);
  for (size_t i = 0; i < mm->size_of_; i++) ((unsigned char *)m)[i] = (unsigned char)(i * 7 + 1);
  rcl_serialized_message_t cdr = rmw_get_zero_initialized_serialized_message();
  rcl_allocator_t a = rcl_get_default_allocator();
  rmw_serialized_message_init(&cdr, 0, &a);
  if (rmw_serialize(m, t, &cdr) == RMW_RET_OK)
    printf("cdr len %zu (sizeof+4 = %zu) body==struct %d\n", cdr.buffer_length, mm->size_of_ + 4,
           cdr.buffer_length == mm->size_of_ + 4 &&
               memcmp(cdr.buffer + 4, m, mm->size_of_) == 0);

  // Wait for match.
  for (int i = 0; i < 200; i++) {
    size_t n = 0;
    rcl_subscription_get_publisher_count(&sub, &n);
    if (n) break;
    struct timespec ts_ = {0, 10000000};
    nanosleep(&ts_, NULL);
  }

  void *loan = NULL;
  rcl_ret_t br = rcl_borrow_loaned_message(&pub, t, &loan);
  printf("borrow -> %d loan %p\n", (int)br, loan);
  if (br == RCL_RET_OK) {
    memcpy(loan, m, mm->size_of_);
    CHECK(rcl_publish_loaned_message(&pub, loan, NULL));
  } else {
    rcl_reset_error();
    CHECK(rcl_publish(&pub, m, NULL));
  }

  rcl_wait_set_t ws = rcl_get_zero_initialized_wait_set();
  CHECK(rcl_wait_set_init(&ws, 1, 0, 0, 0, 0, 0, &ctx, a));
  rcl_wait_set_clear(&ws);
  rcl_wait_set_add_subscription(&ws, &sub, NULL);
  CHECK(rcl_wait(&ws, RCL_S_TO_NS(2)));

  void *got = NULL;
  rmw_message_info_t info = rmw_get_zero_initialized_message_info();
  rcl_ret_t tr = rcl_take_loaned_message(&sub, &got, &info, NULL);
  printf("take_loaned -> %d ptr %p\n", (int)tr, got);
  if (tr == RCL_RET_OK) {
    printf("loaned content == sent %d\n", memcmp(got, m, mm->size_of_) == 0);
    CHECK(rcl_return_loaned_message_from_subscription(&sub, got));
  } else {
    rcl_reset_error();
    void *out = calloc(1, mm->size_of_);
    mm->init_function(out, ROSIDL_RUNTIME_C_MSG_INIT_ZERO);
    rcl_ret_t r2 = rcl_take(&sub, out, &info, NULL);
    printf("take -> %d content == sent %d\n", (int)r2, memcmp(out, m, mm->size_of_) == 0);
  }

  rcl_wait_set_fini(&ws);
  rcl_subscription_fini(&sub, &node);
  rcl_publisher_fini(&pub, &node);
  rcl_node_fini(&node);
  rcl_shutdown(&ctx);
  return 0;
}
