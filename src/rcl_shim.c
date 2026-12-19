#define _POSIX_C_SOURCE 200809L /* strdup under -std=c11 */
/* rclemela: the C side of `Rcl` (`@external(c, "./rcl_shim.c", ...)` in rcl.emel).
 *
 * Only boundary types cross into Emela (spec 12.4): handles are `void *`, messages are CDR
 * `Bytes`. Type support is looked up at run time from the type name (`pkg/msg/Name`), the same way
 * `ros2 topic` does, so Emela never sees a generated C struct. */
#include <dlfcn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <rcl/rcl.h>
#include <rcutils/error_handling.h>
#include <rosidl_runtime_c/message_type_support_struct.h>

#include "emela.h"

static char last_error[1024] = "";

/* fini results are not actionable on the way out. */
static void ignore(rcl_ret_t r) { (void)r; }

static void set_error(const char *what) {
  snprintf(last_error, sizeof last_error, "%s: %s", what,
           rcutils_error_is_set() ? rcutils_get_error_string().str : "unknown error");
  rcutils_reset_error();
}

/* The message of the last failure, for RclError. */
char *emela_rcl_last_error(void) { return strdup(last_error); }

bool emela_rcl_is_null(void *h) { return h == NULL; }

/* ---- node (owns its context) ---- */

typedef struct {
  rcl_context_t context;
  rcl_node_t node;
} em_rcl_node;

void *emela_rcl_node_create(const char *name, const char *ns) {
  em_rcl_node *n = calloc(1, sizeof *n);
  if (!n) return NULL;
  rcl_allocator_t alloc = rcl_get_default_allocator();
  rcl_init_options_t opts = rcl_get_zero_initialized_init_options();
  if (rcl_init_options_init(&opts, alloc) != RCL_RET_OK) {
    set_error("rcl_init_options_init");
    free(n);
    return NULL;
  }
  n->context = rcl_get_zero_initialized_context();
  if (rcl_init(0, NULL, &opts, &n->context) != RCL_RET_OK) {
    set_error("rcl_init");
    ignore(rcl_init_options_fini(&opts));
    free(n);
    return NULL;
  }
  ignore(rcl_init_options_fini(&opts));
  n->node = rcl_get_zero_initialized_node();
  rcl_node_options_t nopts = rcl_node_get_default_options();
  if (rcl_node_init(&n->node, name, ns, &n->context, &nopts) != RCL_RET_OK) {
    set_error("rcl_node_init");
    ignore(rcl_shutdown(&n->context));
    ignore(rcl_context_fini(&n->context));
    free(n);
    return NULL;
  }
  return n;
}

void emela_rcl_node_destroy(void *h) {
  em_rcl_node *n = h;
  if (!n) return;
  ignore(rcl_node_fini(&n->node));
  ignore(rcl_shutdown(&n->context));
  ignore(rcl_context_fini(&n->context));
  free(n);
}

/* ---- type support by name: "std_msgs/msg/String" ---- */

static const rosidl_message_type_support_t *find_type_support(const char *type_name) {
  char pkg[256], kind[32], name[256];
  if (sscanf(type_name, "%255[^/]/%31[^/]/%255s", pkg, kind, name) != 3) {
    snprintf(last_error, sizeof last_error, "bad type name `%s` (want pkg/msg/Name)", type_name);
    return NULL;
  }
  char lib[600], sym[900];
  snprintf(lib, sizeof lib, "lib%s__rosidl_typesupport_c.so", pkg);
  snprintf(sym, sizeof sym, "rosidl_typesupport_c__get_message_type_support_handle__%s__%s__%s", pkg,
           kind, name);
  void *dl = dlopen(lib, RTLD_NOW | RTLD_GLOBAL); /* kept open for the life of the process */
  if (!dl) {
    snprintf(last_error, sizeof last_error, "dlopen %s: %s", lib, dlerror());
    return NULL;
  }
  typedef const rosidl_message_type_support_t *(*get_ts)(void);
  get_ts f = (get_ts)dlsym(dl, sym);
  if (!f) {
    snprintf(last_error, sizeof last_error, "dlsym %s: %s", sym, dlerror());
    return NULL;
  }
  return f();
}

/* ---- publisher ---- */

typedef struct {
  rcl_publisher_t pub;
  rcl_node_t *node;
} em_rcl_pub;

void *emela_rcl_publisher_create(void *node_h, const char *topic, const char *type_name) {
  em_rcl_node *n = node_h;
  const rosidl_message_type_support_t *ts = find_type_support(type_name);
  if (!ts) return NULL;
  em_rcl_pub *p = calloc(1, sizeof *p);
  if (!p) return NULL;
  p->pub = rcl_get_zero_initialized_publisher();
  p->node = &n->node;
  rcl_publisher_options_t opts = rcl_publisher_get_default_options();
  if (rcl_publisher_init(&p->pub, &n->node, ts, topic, &opts) != RCL_RET_OK) {
    set_error("rcl_publisher_init");
    free(p);
    return NULL;
  }
  return p;
}

void emela_rcl_publisher_destroy(void *h) {
  em_rcl_pub *p = h;
  if (!p) return;
  ignore(rcl_publisher_fini(&p->pub, p->node));
  free(p);
}

/* Publishes one CDR-serialized message (with its 4-byte encapsulation header). */
bool emela_rcl_publish(void *h, const uint8_t *data, size_t len) {
  em_rcl_pub *p = h;
  rcl_serialized_message_t msg = rmw_get_zero_initialized_serialized_message();
  msg.buffer = (uint8_t *)data; /* rmw only reads it */
  msg.buffer_length = len;
  msg.buffer_capacity = len;
  msg.allocator = rcl_get_default_allocator();
  if (rcl_publish_serialized_message(&p->pub, &msg, NULL) != RCL_RET_OK) {
    set_error("rcl_publish_serialized_message");
    return false;
  }
  return true;
}
