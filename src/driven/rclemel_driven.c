#define _GNU_SOURCE /* RTLD_DEFAULT */
/* rclemela C-driven mode (docs/design/c-driven.md). C owns main and one rcl_wait loop and calls
 * the entry adapters of Rcl.Driven, one launch per event:
 *
 *   char *rclemel_on_start(const char *name)               once: the table of the node
 *   em_bytes rclemel_on_message(const uint8_t *, size_t)   per sample: the reply to publish
 *   em_bytes rclemel_on_tick(const uint8_t *, size_t)      per tick, with the latest sample
 *
 * Before rcl_init, each handler is also called once with no bytes and answers with the type it
 * takes, which must match the table.
 *
 * run.sh links this file into every native build with -Wl,--wrap=main and -rdynamic. `main driven
 * <node> [--ros-args ...]` runs the loop; any other command goes on to the Emela main.
 *
 * Exports run on the loop thread only, one at a time (16.7.6 of the spec makes anything else a
 * defect or unspecified). No rmw callback is registered, so no DDS thread enters this file; the
 * signal thread only sets a flag and triggers a guard condition; every export call goes through
 * rcld_enter, which checks both. driven_smoke.sh greps for the first and the last. */
#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <rcl/rcl.h>
#include <rcutils/error_handling.h>
#include <rmw/serialized_message.h>
#include <rosidl_runtime_c/message_type_support_struct.h>

#include "emela.h"

int __real_main(int argc, char **argv);

typedef em_bytes (*rcld_export)(const uint8_t *cdr, size_t len);
typedef char *(*rcld_table_export)(const char *name);

#define RCLD_BURST 64 /* samples taken from one subscription per wake, so a flood cannot starve timers */

typedef struct rcld_qos { /* the codes of Rcl.Qos, as rcl_shim.c reads them; -1 ms is infinite */
  int history, depth, reliability, durability, liveliness;
  long deadline_ms, lifespan_ms, lease_ms;
} rcld_qos;

typedef struct rcld_publisher {
  char *topic, *type_name;
  rcld_qos qos;
  rcl_publisher_t rcl;
  bool live;
} rcld_publisher;

typedef struct rcld_subscription {
  char *topic, *type_name;
  rcld_qos qos;
  char *call_name; /* NULL: the sample is only kept as the latest */
  rcld_export call;
  bool keep_latest; /* an `every` reads it */
  uint8_t *latest;
  size_t latest_len;
  bool has_latest;
  rcl_subscription_t rcl;
  rcl_serialized_message_t buf;
  bool live;
} rcld_subscription;

typedef struct rcld_timer {
  int64_t period_ms;
  char *latest_topic;
  rcld_subscription *latest;
  char *call_name;
  rcld_export call;
  rcl_timer_t rcl;
  bool live;
} rcld_timer;

/* The node: what the table declares, then what rcl made of it. Each `live` flag says what teardown
 * finalizes, so one teardown serves every failure point of setup. */
typedef struct rcld {
  char *name;
  rcld_publisher *pubs;
  size_t npubs;
  rcld_subscription *subs;
  size_t nsubs;
  rcld_timer *timers;
  size_t ntimers;

  rcl_init_options_t options;
  rcl_context_t context;
  rcl_node_t node;
  rcl_clock_t clock;
  rcl_wait_set_t ws;
  bool options_live, context_live, node_live, clock_live, wake_live, ws_live, signals_live;
  pthread_t signal_thread;
} rcld;

/* ---- Signals: blocked everywhere, waited for by one thread ---- */

static atomic_int rcld_stop;             /* the signal that stopped the loop, 0 while it runs */
static atomic_bool rcld_triggered;       /* the signal thread is done with rcld_wake */
static rcl_guard_condition_t rcld_wake;  /* wakes rcl_wait for that signal */
static sigset_t rcld_signals;

static void *rcld_signal_main(void *arg) {
  (void)arg;
  int sig;
  if (sigwait(&rcld_signals, &sig) != 0) return NULL;
  int old;
  pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old);
  atomic_store(&rcld_stop, sig);
  (void)rcl_trigger_guard_condition(&rcld_wake);
  atomic_store(&rcld_triggered, true);
  pthread_setcancelstate(old, NULL);
  if (sigwait(&rcld_signals, &sig) == 0) _exit(128 + sig); /* a second signal while shutting down */
  return NULL;
}

/* ---- Errors ---- */

static void rcld_rcl_error(const char *what) {
  fprintf(stderr, "rclemel: %s: %s\n", what,
          rcutils_error_is_set() ? rcutils_get_error_string().str : "unknown error");
  rcutils_reset_error();
}

/* ---- Export calls: the loop thread only, one at a time ---- */

static pthread_t rcld_loop_thread;
static atomic_bool rcld_calling;

static void rcld_enter(const char *name) {
  if (!pthread_equal(pthread_self(), rcld_loop_thread) || atomic_exchange(&rcld_calling, true)) {
    fprintf(stderr, "rclemel: export `%s` called outside the loop thread or during another export\n",
            name);
    abort();
  }
}

static void rcld_leave(void) { atomic_store(&rcld_calling, false); }

static uint32_t rcld_le32(const uint8_t *p) {
  return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* One length-prefixed field of a reply at *at; false when the reply ends inside it. */
static bool rcld_field(const uint8_t *p, size_t len, size_t *at, const uint8_t **out, size_t *n) {
  if (len - *at < 4) return false;
  size_t k = rcld_le32(p + *at);
  if (len - *at - 4 < k) return false;
  *out = p + *at + 4;
  *n = k;
  *at += 4 + k;
  return true;
}

static rcld_publisher *rcld_publisher_named(rcld *d, const uint8_t *topic, size_t n) {
  for (size_t i = 0; i < d->npubs; i++)
    if (strlen(d->pubs[i].topic) == n && memcmp(d->pubs[i].topic, topic, n) == 0) return &d->pubs[i];
  return NULL;
}

/* A reply: 'p' <topic> <cdr> publishes, 'e' <text> is printed (docs/design/c-driven.md). */
static void rcld_route(rcld *d, const char *name, const uint8_t *p, size_t len) {
  size_t at = 0;
  while (at < len) {
    size_t start = at;
    uint8_t tag = p[at++];
    const uint8_t *a, *cdr;
    size_t alen, cdr_len;
    bool whole = rcld_field(p, len, &at, &a, &alen);
    if (whole && tag == 'e') {
      fprintf(stderr, "rclemel: %s: %.*s\n", name, (int)alen, (const char *)a);
      continue;
    }
    if (!whole || tag != 'p' || !rcld_field(p, len, &at, &cdr, &cdr_len)) {
      fprintf(stderr, "rclemel: %s returned a malformed reply (record at byte %zu)\n", name, start);
      return;
    }
    rcld_publisher *pub = rcld_publisher_named(d, a, alen);
    if (!pub) {
      fprintf(stderr, "rclemel: %s sent to %.*s, which the table has no publisher for\n", name,
              (int)alen, (const char *)a);
      continue;
    }
    rcl_serialized_message_t m = {
      .buffer = (uint8_t *)cdr,
      .buffer_length = cdr_len,
      .buffer_capacity = cdr_len,
      .allocator = rcl_get_default_allocator(),
    };
    if (rcl_publish_serialized_message(&pub->rcl, &m, NULL) != RCL_RET_OK)
      rcld_rcl_error("rcl_publish_serialized_message");
  }
}

static em_bytes rcld_invoke(const char *name, rcld_export f, const uint8_t *cdr, size_t len) {
  rcld_enter(name);
  em_bytes reply = f(cdr, len);
  rcld_leave();
  return reply;
}

static void rcld_call(rcld *d, const char *name, rcld_export f, const uint8_t *cdr, size_t len) {
  em_bytes reply = rcld_invoke(name, f, cdr, len);
  rcld_route(d, name, reply.data, reply.len);
  free(reply.data);
}

/* ---- The table ---- */

static bool rcld_fail(char *err, size_t cap, int line, const char *fmt, const char *arg) {
  int k = snprintf(err, cap, "line %d: ", line);
  if (k > 0 && (size_t)k < cap) snprintf(err + k, cap - (size_t)k, fmt, arg);
  return false;
}

static bool rcld_int(const char *s, long lo, long hi, long *out) {
  char *end;
  long v = strtol(s, &end, 10);
  if (end == s || *end != '\0' || v < lo || v > hi) return false;
  *out = v;
  return true;
}

/* A time of 0 and a KeepLast depth of 0 are refused, as qos_of in rcl_shim.c refuses them: rmw
 * would read them as its default. */
static bool rcld_ms(const char *s, long *out) {
  return rcld_int(s, -1, 1000000000000L, out) && *out != 0;
}

static bool rcld_parse_qos(char **f, rcld_qos *q) {
  long h, depth, r, dur, live, deadline, lifespan, lease;
  if (!rcld_int(f[0], 0, 1, &h) || !rcld_int(f[1], h ? 0 : 1, 1000000, &depth) ||
      !rcld_int(f[2], 0, 1, &r) || !rcld_int(f[3], 0, 1, &dur) || !rcld_ms(f[4], &deadline) ||
      !rcld_ms(f[5], &lifespan) || !rcld_int(f[6], 1, 3, &live) || live == 2 ||
      !rcld_ms(f[7], &lease))
    return false;
  *q = (rcld_qos){(int)h, (int)depth, (int)r, (int)dur, (int)live, deadline, lifespan, lease};
  return true;
}

static void *rcld_grow(void *p, size_t n, size_t size) {
  void *q = realloc(p, (n + 1) * size);
  if (!q) abort();
  memset((char *)q + n * size, 0, size);
  return q;
}

static char *rcld_dup(const char *s) {
  char *c = strdup(s);
  if (!c) abort();
  return c;
}

static bool rcld_topic_taken(rcld *d, const char *topic, bool subscription) {
  if (subscription) {
    for (size_t i = 0; i < d->nsubs; i++)
      if (strcmp(d->subs[i].topic, topic) == 0) return true;
  } else {
    for (size_t i = 0; i < d->npubs; i++)
      if (strcmp(d->pubs[i].topic, topic) == 0) return true;
  }
  return false;
}

/* Fills d from the text of rclemel_on_start; on failure err says which line and why. */
static bool rcld_parse(const char *text, rcld *d, char *err, size_t cap) {
  char *copy = rcld_dup(text), *save_line = NULL;
  bool ok = true;
  int line = 0;
  for (char *l = strtok_r(copy, "\n", &save_line); l && ok; l = strtok_r(NULL, "\n", &save_line)) {
    line++;
    if (strncmp(l, "refused ", 8) == 0) {
      ok = rcld_fail(err, cap, line, "%s", l + 8);
      break;
    }
    char *f[12], *save = NULL;
    int n = 0;
    for (char *w = strtok_r(l, " ", &save); w; w = strtok_r(NULL, " ", &save)) {
      if (n == 12) {
        ok = rcld_fail(err, cap, line, "too many fields", "");
        break;
      }
      f[n++] = w;
    }
    if (!ok) break;
    if (n == 0) {
      ok = rcld_fail(err, cap, line, "empty line", "");
    } else if (strcmp(f[0], "node") == 0) {
      ok = n == 2 && line == 1 ? (d->name = rcld_dup(f[1]), true)
                               : rcld_fail(err, cap, line, "`node <name>` comes first, once", "");
    } else if (!d->name) {
      ok = rcld_fail(err, cap, line, "the table starts with `node <name>`", "");
    } else if (strcmp(f[0], "publisher") == 0 && n == 11) {
      rcld_qos q;
      if (!rcld_parse_qos(f + 3, &q)) ok = rcld_fail(err, cap, line, "bad QoS fields", "");
      else if (rcld_topic_taken(d, f[1], false))
        ok = rcld_fail(err, cap, line, "a second publisher for %s", f[1]);
      else {
        d->pubs = rcld_grow(d->pubs, d->npubs, sizeof *d->pubs);
        d->pubs[d->npubs++] = (rcld_publisher){.topic = rcld_dup(f[1]), .type_name = rcld_dup(f[2]), .qos = q};
      }
    } else if (strcmp(f[0], "subscription") == 0 && n == 12) {
      rcld_qos q;
      if (!rcld_parse_qos(f + 3, &q)) ok = rcld_fail(err, cap, line, "bad QoS fields", "");
      else if (rcld_topic_taken(d, f[1], true))
        ok = rcld_fail(err, cap, line, "a second subscription to %s", f[1]);
      else {
        d->subs = rcld_grow(d->subs, d->nsubs, sizeof *d->subs);
        d->subs[d->nsubs++] = (rcld_subscription){
          .topic = rcld_dup(f[1]),
          .type_name = rcld_dup(f[2]),
          .qos = q,
          .call_name = strcmp(f[11], "-") == 0 ? NULL : rcld_dup(f[11]),
        };
      }
    } else if (strcmp(f[0], "every") == 0 && n == 4) {
      long ms;
      if (!rcld_int(f[1], 1, 86400000, &ms)) ok = rcld_fail(err, cap, line, "bad period `%s`", f[1]);
      else {
        d->timers = rcld_grow(d->timers, d->ntimers, sizeof *d->timers);
        d->timers[d->ntimers++] = (rcld_timer){
          .period_ms = ms, .latest_topic = rcld_dup(f[2]), .call_name = rcld_dup(f[3])};
      }
    } else {
      ok = rcld_fail(err, cap, line, "unknown entry `%s` or wrong number of fields", f[0]);
    }
  }
  if (ok && !d->name) ok = rcld_fail(err, cap, 1, "the table is empty", "");
  free(copy);
  return ok;
}

/* A name of the table, looked up among the program's own symbols: with -rdynamic, dlsym would also
 * find libc's, and calling `free` as an export would crash instead of failing here. */
static rcld_export rcld_export_named(const char *name, char *err, size_t cap) {
  void *f = dlsym(RTLD_DEFAULT, name);
  Dl_info in_f, in_main;
  if (!f || !dladdr(f, &in_f) || !dladdr((void *)__real_main, &in_main) ||
      in_f.dli_fbase != in_main.dli_fbase) {
    snprintf(err, cap, "no export `%s` (an @entry fn for its adapter in src/main.emel)", name);
    return NULL;
  }
  return (rcld_export)f;
}

/* Asks a handler which message type it takes (a 't' record answers no bytes) and compares it with
 * the type the table gives its topic, so a mismatch stops the program instead of failing every
 * sample. */
static bool rcld_takes(const char *name, rcld_export f, const char *topic, const char *type_name,
                       char *err, size_t cap) {
  em_bytes r = rcld_invoke(name, f, NULL, 0);
  size_t at = 1, n = 0;
  const uint8_t *t = NULL;
  bool ok = r.len > 0 && r.data[0] == 't' && rcld_field(r.data, r.len, &at, &t, &n) && at == r.len;
  if (!ok) snprintf(err, cap, "`%s` did not say which type it takes", name);
  else if (strlen(type_name) != n || memcmp(type_name, t, n) != 0) {
    snprintf(err, cap, "%s is a %s in the table, but `%s` takes a %.*s", topic, type_name, name,
             (int)n, (const char *)t);
    ok = false;
  }
  free(r.data);
  return ok;
}

/* Binds the export names of the table to functions and each `every` to its subscription. */
static bool rcld_resolve(rcld *d, char *err, size_t cap) {
  for (size_t i = 0; i < d->nsubs; i++) {
    rcld_subscription *s = &d->subs[i];
    if (!s->call_name) continue;
    if (!(s->call = rcld_export_named(s->call_name, err, cap))) return false;
    if (!rcld_takes(s->call_name, s->call, s->topic, s->type_name, err, cap)) return false;
  }
  for (size_t i = 0; i < d->ntimers; i++) {
    rcld_timer *t = &d->timers[i];
    for (size_t k = 0; k < d->nsubs && !t->latest; k++)
      if (strcmp(d->subs[k].topic, t->latest_topic) == 0) t->latest = &d->subs[k];
    if (!t->latest) {
      snprintf(err, cap, "`every` reads %s, which has no subscription", t->latest_topic);
      return false;
    }
    t->latest->keep_latest = true;
    if (!(t->call = rcld_export_named(t->call_name, err, cap))) return false;
    if (!rcld_takes(t->call_name, t->call, t->latest->topic, t->latest->type_name, err, cap))
      return false;
  }
  return true;
}

/* ---- Type support by name, as rcl_shim.c finds it ---- */

static const rosidl_message_type_support_t *rcld_types(const char *type_name) {
  char pkg[256], kind[32], name[256], lib[600], sym[1000];
  if (sscanf(type_name, "%255[^/]/%31[^/]/%255s", pkg, kind, name) != 3) {
    fprintf(stderr, "rclemel: bad message type name `%s`\n", type_name);
    return NULL;
  }
  snprintf(lib, sizeof lib, "lib%s__rosidl_typesupport_c.so", pkg);
  snprintf(sym, sizeof sym,
           "rosidl_typesupport_c__get_message_type_support_handle__%s__%s__%s", pkg, kind, name);
  void *dl = dlopen(lib, RTLD_NOW | RTLD_GLOBAL); /* kept open for the life of the process */
  void *f = dl ? dlsym(dl, sym) : NULL;
  if (!f) {
    fprintf(stderr, "rclemel: type support for %s: %s\n", type_name, dlerror());
    return NULL;
  }
  return ((const rosidl_message_type_support_t * (*)(void)) f)();
}

static rmw_time_t rcld_time(long ms) {
  if (ms < 0) return (rmw_time_t)RMW_DURATION_INFINITE;
  return (rmw_time_t){(uint64_t)(ms / 1000), (uint64_t)(ms % 1000) * 1000000u};
}

/* The whole profile from the table, as qos_of in rcl_shim.c builds it: no field from a default. */
static rmw_qos_profile_t rcld_rmw_qos(rcld_qos q) {
  rmw_qos_profile_t p;
  memset(&p, 0, sizeof p);
  p.history = q.history ? RMW_QOS_POLICY_HISTORY_KEEP_ALL : RMW_QOS_POLICY_HISTORY_KEEP_LAST;
  p.depth = (size_t)q.depth;
  p.reliability =
    q.reliability ? RMW_QOS_POLICY_RELIABILITY_BEST_EFFORT : RMW_QOS_POLICY_RELIABILITY_RELIABLE;
  p.durability =
    q.durability ? RMW_QOS_POLICY_DURABILITY_TRANSIENT_LOCAL : RMW_QOS_POLICY_DURABILITY_VOLATILE;
  p.deadline = rcld_time(q.deadline_ms);
  p.lifespan = rcld_time(q.lifespan_ms);
  p.liveliness = q.liveliness == 3 ? RMW_QOS_POLICY_LIVELINESS_MANUAL_BY_TOPIC
                                   : RMW_QOS_POLICY_LIVELINESS_AUTOMATIC;
  p.liveliness_lease_duration = rcld_time(q.lease_ms);
  return p;
}

/* ---- rcl: setup, the loop, teardown ---- */

static bool rcld_setup(rcld *d, int argc, char **argv) {
  rcl_allocator_t alloc = rcl_get_default_allocator();
  d->options = rcl_get_zero_initialized_init_options();
  if (rcl_init_options_init(&d->options, alloc) != RCL_RET_OK)
    return rcld_rcl_error("rcl_init_options_init"), false;
  d->options_live = true;
  d->context = rcl_get_zero_initialized_context();
  if (rcl_init(argc, (const char *const *)argv, &d->options, &d->context) != RCL_RET_OK)
    return rcld_rcl_error("rcl_init"), false;
  d->context_live = true;
  d->node = rcl_get_zero_initialized_node();
  rcl_node_options_t node_options = rcl_node_get_default_options();
  if (rcl_node_init(&d->node, d->name, "/", &d->context, &node_options) != RCL_RET_OK)
    return rcld_rcl_error("rcl_node_init"), false;
  d->node_live = true;
  if (rcl_clock_init(RCL_STEADY_TIME, &d->clock, &alloc) != RCL_RET_OK)
    return rcld_rcl_error("rcl_clock_init"), false;
  d->clock_live = true;

  for (size_t i = 0; i < d->npubs; i++) {
    rcld_publisher *p = &d->pubs[i];
    const rosidl_message_type_support_t *types = rcld_types(p->type_name);
    if (!types) return false;
    p->rcl = rcl_get_zero_initialized_publisher();
    rcl_publisher_options_t o = rcl_publisher_get_default_options();
    o.qos = rcld_rmw_qos(p->qos);
    if (rcl_publisher_init(&p->rcl, &d->node, types, p->topic, &o) != RCL_RET_OK)
      return rcld_rcl_error("rcl_publisher_init"), false;
    p->live = true;
  }
  for (size_t i = 0; i < d->nsubs; i++) {
    rcld_subscription *s = &d->subs[i];
    const rosidl_message_type_support_t *types = rcld_types(s->type_name);
    if (!types) return false;
    s->buf = rmw_get_zero_initialized_serialized_message();
    if (rmw_serialized_message_init(&s->buf, 0, &alloc) != RMW_RET_OK)
      return rcld_rcl_error("rmw_serialized_message_init"), false;
    s->rcl = rcl_get_zero_initialized_subscription();
    rcl_subscription_options_t o = rcl_subscription_get_default_options();
    o.qos = rcld_rmw_qos(s->qos);
    s->live = true; /* buf is live from here; rcl.impl says whether the subscription is */
    if (rcl_subscription_init(&s->rcl, &d->node, types, s->topic, &o) != RCL_RET_OK)
      return rcld_rcl_error("rcl_subscription_init"), false;
  }
  for (size_t i = 0; i < d->ntimers; i++) {
    rcld_timer *t = &d->timers[i];
    t->rcl = rcl_get_zero_initialized_timer();
    if (rcl_timer_init2(&t->rcl, &d->clock, &d->context, t->period_ms * 1000000, NULL, alloc,
                        true) != RCL_RET_OK)
      return rcld_rcl_error("rcl_timer_init2"), false;
    t->live = true;
  }

  rcld_wake = rcl_get_zero_initialized_guard_condition();
  if (rcl_guard_condition_init(&rcld_wake, &d->context, rcl_guard_condition_get_default_options()) !=
      RCL_RET_OK)
    return rcld_rcl_error("rcl_guard_condition_init"), false;
  d->wake_live = true;
  d->ws = rcl_get_zero_initialized_wait_set();
  if (rcl_wait_set_init(&d->ws, d->nsubs, 1, d->ntimers, 0, 0, 0, &d->context, alloc) != RCL_RET_OK)
    return rcld_rcl_error("rcl_wait_set_init"), false;
  d->ws_live = true;
  int e = pthread_create(&d->signal_thread, NULL, rcld_signal_main, NULL);
  if (e != 0) return fprintf(stderr, "rclemel: pthread_create: %s\n", strerror(e)), false;
  d->signals_live = true;
  return true;
}

/* False when the take fails: the subscription would stay ready and fail again on every wake. */
static bool rcld_take(rcld *d, rcld_subscription *s) {
  for (int k = 0; k < RCLD_BURST && !atomic_load(&rcld_stop); k++) {
    rmw_message_info_t info = rmw_get_zero_initialized_message_info();
    rcl_ret_t r = rcl_take_serialized_message(&s->rcl, &s->buf, &info, NULL);
    if (r == RCL_RET_SUBSCRIPTION_TAKE_FAILED) return true;
    if (r != RCL_RET_OK) {
      rcld_rcl_error("rcl_take_serialized_message");
      return false;
    }
    if (s->keep_latest) {
      uint8_t *copy = realloc(s->latest, s->buf.buffer_length ? s->buf.buffer_length : 1);
      if (!copy) abort();
      memcpy(copy, s->buf.buffer, s->buf.buffer_length);
      s->latest = copy;
      s->latest_len = s->buf.buffer_length;
      s->has_latest = true;
    }
    if (s->call) rcld_call(d, s->call_name, s->call, s->buf.buffer, s->buf.buffer_length);
  }
  return true;
}

/* Until a signal arrives: 0, or 1 when rcl fails. Subscriptions before timers, so a tick that was
 * ready together with a sample reads that sample. */
static int rcld_loop(rcld *d) {
  while (!atomic_load(&rcld_stop)) {
    rcl_ret_t r = rcl_wait_set_clear(&d->ws);
    if (r == RCL_RET_OK) r = rcl_wait_set_add_guard_condition(&d->ws, &rcld_wake, NULL);
    for (size_t i = 0; i < d->nsubs && r == RCL_RET_OK; i++)
      r = rcl_wait_set_add_subscription(&d->ws, &d->subs[i].rcl, NULL);
    for (size_t i = 0; i < d->ntimers && r == RCL_RET_OK; i++)
      r = rcl_wait_set_add_timer(&d->ws, &d->timers[i].rcl, NULL);
    if (r == RCL_RET_OK) r = rcl_wait(&d->ws, -1);
    if (r == RCL_RET_TIMEOUT) continue;
    if (r != RCL_RET_OK) return rcld_rcl_error("rcl_wait"), 1;
    if (atomic_load(&rcld_stop)) break;
    for (size_t i = 0; i < d->nsubs; i++)
      if (d->ws.subscriptions[i] && !rcld_take(d, &d->subs[i])) return 1;
    for (size_t i = 0; i < d->ntimers && !atomic_load(&rcld_stop); i++) {
      rcld_timer *t = &d->timers[i];
      if (!d->ws.timers[i]) continue;
      r = rcl_timer_call(&t->rcl);
      if (r == RCL_RET_TIMER_CANCELED) continue;
      if (r != RCL_RET_OK) return rcld_rcl_error("rcl_timer_call"), 1;
      if (t->latest->has_latest) rcld_call(d, t->call_name, t->call, t->latest->latest, t->latest->latest_len);
    }
  }
  return 0;
}

static void rcld_signals_stop(rcld *d) {
  pthread_cancel(d->signal_thread);
  pthread_join(d->signal_thread, NULL);
  d->signals_live = false;
}

/* Finalizes whatever setup made, in reverse; safe after a setup that failed anywhere. A signal
 * thread that has triggered rcld_wake no longer touches it, so it keeps waiting through the rcl
 * shutdown, which can block, and a second Ctrl-C still ends the process. Any other signal thread
 * is joined before rcld_wake goes away. */
static void rcld_teardown(rcld *d) {
  if (d->signals_live && !atomic_load(&rcld_triggered)) rcld_signals_stop(d);
  if (d->ws_live) (void)rcl_wait_set_fini(&d->ws);
  if (d->wake_live) (void)rcl_guard_condition_fini(&rcld_wake);
  for (size_t i = 0; i < d->ntimers; i++)
    if (d->timers[i].live) (void)rcl_timer_fini(&d->timers[i].rcl);
  for (size_t i = 0; i < d->nsubs; i++) {
    rcld_subscription *s = &d->subs[i];
    if (!s->live) continue;
    if (s->rcl.impl) (void)rcl_subscription_fini(&s->rcl, &d->node);
    (void)rmw_serialized_message_fini(&s->buf);
  }
  for (size_t i = 0; i < d->npubs; i++)
    if (d->pubs[i].live) (void)rcl_publisher_fini(&d->pubs[i].rcl, &d->node);
  if (d->clock_live) (void)rcl_clock_fini(&d->clock);
  if (d->node_live) (void)rcl_node_fini(&d->node);
  if (d->context_live) {
    (void)rcl_shutdown(&d->context);
    (void)rcl_context_fini(&d->context);
  }
  if (d->options_live) (void)rcl_init_options_fini(&d->options);
  rcutils_reset_error();
  if (d->signals_live) rcld_signals_stop(d);
}

static void rcld_free(rcld *d) {
  for (size_t i = 0; i < d->npubs; i++) free(d->pubs[i].topic), free(d->pubs[i].type_name);
  for (size_t i = 0; i < d->nsubs; i++) {
    rcld_subscription *s = &d->subs[i];
    free(s->topic), free(s->type_name), free(s->call_name), free(s->latest);
  }
  for (size_t i = 0; i < d->ntimers; i++) free(d->timers[i].latest_topic), free(d->timers[i].call_name);
  free(d->pubs), free(d->subs), free(d->timers), free(d->name);
}

/* argv[0] is the node to run, the rest goes to rcl_init (--ros-args ...). Exit codes: 0 after a
 * signal, 1 when setup or rcl_wait fails, 2 for a node the program does not have. */
static int rcld_main(int argc, char **argv) {
  if (argc < 1) {
    fprintf(stderr, "usage: main driven <node> [--ros-args ...]\n");
    return 2;
  }
  /* Before rcl_init, so every thread rcl and Fast DDS start inherits the mask. A shell starts a
   * background job with SIGINT ignored, and sigwait on an ignored signal is unspecified, so both go
   * back to the default. */
  sigemptyset(&rcld_signals);
  sigaddset(&rcld_signals, SIGINT);
  sigaddset(&rcld_signals, SIGTERM);
  pthread_sigmask(SIG_BLOCK, &rcld_signals, NULL);
  signal(SIGINT, SIG_DFL);
  signal(SIGTERM, SIG_DFL);
  rcld_loop_thread = pthread_self();

  rcld_table_export table_of = (rcld_table_export)dlsym(RTLD_DEFAULT, "rclemel_on_start");
  if (!table_of) {
    fprintf(stderr, "rclemel: no export `rclemel_on_start`: write @entry(Driven.on_start) in "
                    "src/main.emel and link with -rdynamic\n");
    return 1;
  }
  rcld_enter("rclemel_on_start");
  char *text = table_of(argv[0]);
  rcld_leave();
  if (text[0] == '\0') {
    free(text);
    fprintf(stderr, "rclemel: no driven node named `%s`\n", argv[0]);
    return 2;
  }
  rcld d = {0};
  char err[512];
  bool ok = rcld_parse(text, &d, err, sizeof err) && rcld_resolve(&d, err, sizeof err);
  if (!ok) fprintf(stderr, "rclemel: the table of `%s`: %s\n", argv[0], err);
  free(text);
  int code = 1;
  if (ok && rcld_setup(&d, argc, argv)) {
    fprintf(stderr, "rclemel: driven node %s: %zu publishers, %zu subscriptions, %zu timers\n",
            d.name, d.npubs, d.nsubs, d.ntimers);
    code = rcld_loop(&d);
  }
  rcld_teardown(&d);
  rcld_free(&d);
  return code;
}

int __wrap_main(int argc, char **argv) {
  if (argc >= 2 && strcmp(argv[1], "driven") == 0) return rcld_main(argc - 2, argv + 2);
  return __real_main(argc, argv);
}
