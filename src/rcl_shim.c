#define _POSIX_C_SOURCE 200809L
/* rclemela: the C side of `Rcl` (`@external(c, "./rcl_shim.c", ...)` in rcl.emel).
 * Data structures and the protocol are documented in rcl_shim.h; this file follows it. */
#include "rcl_shim.h"

#include <dlfcn.h>
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <rcl/event.h>
#include <rcl/graph.h>
#include <rcl/logging.h>
#include <rcl/logging_rosout.h>
#include <rcl_yaml_param_parser/parser.h>
#include <rcutils/error_handling.h>
#include <rcutils/logging.h>
#include <rmw/rmw.h>
#include <rmw/serialized_message.h>
#include <rosidl_runtime_c/message_initialization.h>
#include <rosidl_typesupport_introspection_c/service_introspection.h>

_Static_assert(sizeof(void *) == 8, "handles travel as user_data pointers");

/* ---- Thread-local status and error text (rcutils' error state is per thread too) ---- */

static _Thread_local int32_t tl_status = RCLEM_OK;
static _Thread_local char tl_error[1024];

static int32_t fail_rcl(const char *what) {
  snprintf(tl_error, sizeof tl_error, "%s: %s", what,
           rcutils_error_is_set() ? rcutils_get_error_string().str : "unknown error");
  rcutils_reset_error();
  tl_status = RCLEM_ERROR;
  return RCLEM_ERROR;
}

static int32_t fail_msg(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(tl_error, sizeof tl_error, fmt, ap);
  va_end(ap);
  tl_status = RCLEM_ERROR;
  return RCLEM_ERROR;
}

static int32_t set_status(int32_t s) {
  tl_status = s;
  return s;
}

int32_t rclem_last_status(void) { return tl_status; }

char *rclem_last_error(void) { return strdup(tl_error); }

static void ignore(rcl_ret_t r) { (void)r; }

static em_bytes no_bytes(int32_t status) {
  set_status(status);
  return (em_bytes){NULL, 0};
}

/* ---- The slot table: chunks never freed, handles are generation-tagged indices ---- */

static struct {
  pthread_mutex_t lock;
  _Atomic(rclem_slot *) chunks[RCLEM_MAX_CHUNKS];
  uint32_t used;      /* slots ever handed out */
  uint32_t free_head; /* index + 1, 0 = none */
} table = {.lock = PTHREAD_MUTEX_INITIALIZER};

static int64_t handle_of(rclem_slot *s) {
  return ((int64_t)atomic_load(&s->generation) << 32) | (int64_t)(s->index + 1);
}

/* Lock-free: the slot a handle points at, whatever its generation; NULL if never allocated. */
static rclem_slot *slot_at(int64_t h) {
  if (h <= 0) return NULL;
  uint32_t idx = (uint32_t)(h & 0xffffffff) - 1;
  if (idx >= (uint32_t)RCLEM_CHUNK * RCLEM_MAX_CHUNKS) return NULL;
  rclem_slot *chunk = atomic_load(&table.chunks[idx / RCLEM_CHUNK]);
  return chunk ? &chunk[idx % RCLEM_CHUNK] : NULL;
}

/* Lock-free: safe from DDS threads. NULL for a stale or free handle. */
static rclem_slot *lookup(int64_t h) {
  rclem_slot *s = slot_at(h);
  if (!s || atomic_load(&s->generation) != (uint32_t)(h >> 32) ||
      atomic_load(&s->kind) == RCLEM_FREE)
    return NULL;
  return s;
}

static rclem_slot *slot_alloc(rclem_ctx *ctx, rclem_kind kind) {
  pthread_mutex_lock(&table.lock);
  rclem_slot *s = NULL;
  if (table.free_head) {
    uint32_t idx = table.free_head - 1;
    s = &atomic_load(&table.chunks[idx / RCLEM_CHUNK])[idx % RCLEM_CHUNK];
    table.free_head = s->next_free;
  } else if (table.used < (uint32_t)RCLEM_CHUNK * RCLEM_MAX_CHUNKS) {
    uint32_t idx = table.used++;
    rclem_slot *chunk = atomic_load(&table.chunks[idx / RCLEM_CHUNK]);
    if (!chunk) {
      chunk = calloc(RCLEM_CHUNK, sizeof *chunk);
      if (!chunk) {
        table.used--;
        pthread_mutex_unlock(&table.lock);
        return NULL;
      }
      for (uint32_t i = 0; i < RCLEM_CHUNK; i++) {
        chunk[i].index = (idx / RCLEM_CHUNK) * RCLEM_CHUNK + i;
        atomic_init(&chunk[i].generation, 1);
        pthread_mutex_init(&chunk[i].calls_lock, NULL);
      }
      atomic_store(&table.chunks[idx / RCLEM_CHUNK], chunk);
    }
    s = &chunk[idx % RCLEM_CHUNK];
  }
  if (s) {
    s->ctx = ctx;
    s->node = NULL;
    s->readiness = RCLEM_BY_NOTHING;
    atomic_store(&s->closed, 0);
    atomic_store(&s->wake.task, NULL);
    atomic_store(&s->wake.pending, 0);
    atomic_store(&s->wake.cancelled, 0);
    atomic_store(&s->server_wake.cancelled, 0);
    atomic_store(&s->server_wake.task, NULL);
    atomic_store(&s->server_wake.pending, 0);
    s->watched = s->ws_member = false;
    s->calls = NULL;
    s->msg_types = NULL;
    memset(&s->srv_types, 0, sizeof s->srv_types);
    s->timer_fd = -1;
    s->burst = 0;
    s->yield = false;
    s->taken_at = 0;
    s->parent = NULL;
    s->event_kind = -1;
    memset(s->events, 0, sizeof s->events);
    memset(s->events_seen, 0, sizeof s->events_seen);
    s->event_stashed = false;
    s->event_kept = false;
    atomic_store(&s->triggered, 0);
    atomic_store(&s->kind, kind); /* published last: lookup() now succeeds */
  }
  pthread_mutex_unlock(&table.lock);
  return s;
}

static void slot_free(rclem_slot *s) {
  pthread_mutex_lock(&table.lock);
  atomic_store(&s->kind, RCLEM_FREE);
  unsigned g = atomic_load(&s->generation) + 1;
  atomic_store(&s->generation, (g & 0x7fffffffu) ? (g & 0x7fffffffu) : 1u);
  s->next_free = table.free_head;
  table.free_head = s->index + 1;
  pthread_mutex_unlock(&table.lock);
}

/* ---- The wake protocol (rcl_shim.h, "The wake word") ---- */

static void claim_and_complete(rclem_waiter *w, int32_t status) {
  em_task *t = atomic_exchange(&w->task, NULL);
  if (t) em_complete_int(t, status);
}

/* Any thread. */
static void rclem_notify(rclem_waiter *w) {
  atomic_store(&w->pending, 1);
  claim_and_complete(w, RCLEM_OK);
}

/* Any thread: the entity may have data. A client wakes every parked call and the first to run
 * drains for all: a call woken alone may be interrupted before it runs, stranding the rest. */
static void notify_ready(rclem_slot *s) {
  if (atomic_load(&s->kind) != RCLEM_CLIENT) {
    rclem_notify(&s->wake);
    return;
  }
  atomic_store(&s->wake.pending, 1);
  pthread_mutex_lock(&s->calls_lock);
  for (rclem_call *c = s->calls; c; c = c->next) claim_and_complete(&c->waiter, RCLEM_OK);
  pthread_mutex_unlock(&s->calls_lock);
}

static void keepalive_cb(em_task *task, void *ctx) {
  (void)ctx;
  em_after(RCLEM_KEEPALIVE_MS, task, keepalive_cb, NULL); /* ~35 years; re-arm if ever reached */
}

static void cancel_cb(em_task *task, void *ctx) {
  rclem_waiter *w = ctx;
  atomic_store(&w->cancelled, 1); /* the waiter is gone for good: a client call is abandoned */
  em_task *expected = task;
  if (atomic_compare_exchange_strong(&w->task, &expected, NULL)) {
    em_complete_int(task, RCLEM_CANCELLED);
  } else if (w->arming == task) {
    w->arming_cancelled = true; /* cancelled before it was published: park completes it */
  }
  /* else: a notifier claimed it; its completion stands, the runtime discards the value. */
}

typedef void (*rclem_arm_fn)(rclem_slot *s, em_task *task);

/* A task beside the one parked on a single-task waiter (server and shutdown waits): it polls on its
 * own, every SERVER_POLL_MS, and a cancel completes it. Completing removes both registrations. */
static void poll_cancel_cb(em_task *task, void *ctx) {
  (void)ctx;
  em_complete_int(task, RCLEM_CANCELLED);
}

static void park_polling(em_task *task, em_callback cb, void *ctx) {
  em_on_cancel(task, poll_cancel_cb, NULL);
  em_after(0, task, cb, ctx);
}

static void server_extra_cb(em_task *task, void *ctx) {
  int64_t h = (int64_t)(intptr_t)ctx;
  rclem_slot *s = lookup(h);
  if (!s || atomic_load(&s->closed))
    em_complete_int(task, RCLEM_SHUTDOWN);
  else if (rclem_slot_server_ready(h))
    em_complete_int(task, RCLEM_OK);
  else
    em_after(RCLEM_SERVER_POLL_MS, task, server_extra_cb, ctx);
}

static void shutdown_extra_cb(em_task *task, void *ctx) {
  if (atomic_load(&((rclem_ctx *)ctx)->shutdown))
    em_complete_int(task, RCLEM_OK);
  else
    em_after(RCLEM_SERVER_POLL_MS, task, shutdown_extra_cb, ctx);
}

/* Steps 1-7 of park. `closed` is the slot's or the context's flag; `arm_before` registers a
 * readiness timer before publication (Events timers, server polling); `arm_after` arms a source
 * that does not touch the task (the wait set). */
static void park_on(rclem_waiter *w, atomic_int *closed, em_task *task, rclem_slot *s,
                    rclem_arm_fn arm_before, rclem_arm_fn arm_after) {
  if (atomic_load(closed)) {
    em_complete_int(task, RCLEM_SHUTDOWN);
    return;
  }
  if (atomic_exchange(&w->pending, 0)) {
    em_complete_int(task, RCLEM_OK);
    return;
  }
  /* Only this thread publishes a task, so an occupied waiter stays occupied or is emptied by a
   * notifier, never refilled, while this runs. Several tasks may wait for one server. */
  if (s && w == &s->server_wake && atomic_load(&w->task)) {
    park_polling(task, server_extra_cb, (void *)(intptr_t)handle_of(s));
    return;
  }
  w->arming = task;
  w->arming_cancelled = false;
  em_after(RCLEM_KEEPALIVE_MS, task, keepalive_cb, NULL);
  if (arm_before) arm_before(s, task);
  em_on_cancel(task, cancel_cb, w);
  w->arming = NULL;
  if (w->arming_cancelled) {
    em_complete_int(task, RCLEM_CANCELLED);
    return;
  }
  em_task *expected = NULL;
  if (!atomic_compare_exchange_strong(&w->task, &expected, task)) {
    em_complete_defect(task, "rclemela: two tasks waited on the same entity at once");
    return;
  }
  if (arm_after) arm_after(s, task);
  if (atomic_load(&w->pending) || atomic_load(closed)) {
    expected = task;
    if (atomic_compare_exchange_strong(&w->task, &expected, NULL)) {
      int was_closed = atomic_load(closed);
      if (!was_closed) atomic_store(&w->pending, 0);
      em_complete_int(task, was_closed ? RCLEM_SHUTDOWN : RCLEM_OK);
    }
  }
}

/* ---- Signals: one relay thread per process ---- */

static struct {
  pthread_mutex_t lock;
  int pipe[2];
  bool installed;
  atomic_int got;
  pthread_t thread;
  rclem_ctx *live;
  struct sigaction old_int, old_term;
} sig = {.lock = PTHREAD_MUTEX_INITIALIZER, .pipe = {-1, -1}};

static void request_shutdown(rclem_ctx *ctx);

static void on_signal(int signo) {
  if (atomic_exchange(&sig.got, 1)) {
    signal(signo, SIG_DFL); /* second signal: let it end the process */
    raise(signo);
    return;
  }
  int saved = errno;
  ssize_t r = write(sig.pipe[1], "s", 1);
  (void)r;
  errno = saved;
}

static void *signal_relay(void *arg) {
  (void)arg;
  char c;
  while (read(sig.pipe[0], &c, 1) == 1) {
    if (c == 'q') break; /* the last context went away */
    pthread_mutex_lock(&sig.lock);
    for (rclem_ctx *ctx = sig.live; ctx; ctx = ctx->next_live) request_shutdown(ctx);
    pthread_mutex_unlock(&sig.lock);
  }
  return NULL;
}

static bool signals_attach(rclem_ctx *ctx) {
  pthread_mutex_lock(&sig.lock);
  if (!sig.installed) {
    if (pipe(sig.pipe) != 0) {
      pthread_mutex_unlock(&sig.lock);
      fail_msg("pipe: %s", strerror(errno));
      return false;
    }
    int e = pthread_create(&sig.thread, NULL, signal_relay, NULL);
    if (e != 0) {
      close(sig.pipe[0]);
      close(sig.pipe[1]);
      sig.pipe[0] = sig.pipe[1] = -1;
      pthread_mutex_unlock(&sig.lock);
      fail_msg("pthread_create: signal relay: %s", strerror(e));
      return false;
    }
    atomic_store(&sig.got, 0);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, &sig.old_int);
    sigaction(SIGTERM, &sa, &sig.old_term);
    sig.installed = true;
  }
  ctx->next_live = sig.live;
  sig.live = ctx;
  pthread_mutex_unlock(&sig.lock);
  return true;
}

static void signals_detach(rclem_ctx *ctx) {
  pthread_mutex_lock(&sig.lock);
  for (rclem_ctx **p = &sig.live; *p; p = &(*p)->next_live) {
    if (*p == ctx) {
      *p = ctx->next_live;
      break;
    }
  }
  bool last = sig.installed && !sig.live;
  if (last) {
    sigaction(SIGINT, &sig.old_int, NULL);
    sigaction(SIGTERM, &sig.old_term, NULL);
    sig.installed = false;
  }
  pthread_mutex_unlock(&sig.lock);
  if (last) {
    ssize_t r = write(sig.pipe[1], "q", 1);
    (void)r;
    pthread_join(sig.thread, NULL);
    close(sig.pipe[0]);
    close(sig.pipe[1]);
    sig.pipe[0] = sig.pipe[1] = -1;
  }
}

/* ---- Shutdown: resolves every outstanding wait of the context ---- */

static void shutdown_slot(rclem_slot *s) {
  atomic_store(&s->closed, 1);
  claim_and_complete(&s->wake, RCLEM_SHUTDOWN);
  claim_and_complete(&s->server_wake, RCLEM_SHUTDOWN);
  if (atomic_load(&s->kind) == RCLEM_CLIENT) {
    pthread_mutex_lock(&s->calls_lock);
    for (rclem_call *c = s->calls; c; c = c->next) claim_and_complete(&c->waiter, RCLEM_SHUTDOWN);
    pthread_mutex_unlock(&s->calls_lock);
  }
}

/* Any thread (signal relay, runtime thread). Idempotent. */
static void request_shutdown(rclem_ctx *ctx) {
  if (atomic_exchange(&ctx->shutdown, 1)) return;
  pthread_mutex_lock(&table.lock);
  for (uint32_t i = 0; i < table.used; i++) {
    rclem_slot *s = &atomic_load(&table.chunks[i / RCLEM_CHUNK])[i % RCLEM_CHUNK];
    if (atomic_load(&s->kind) != RCLEM_FREE && s->ctx == ctx) shutdown_slot(s);
  }
  pthread_mutex_unlock(&table.lock);
  claim_and_complete(&ctx->shutdown_wake, RCLEM_OK);
  if (ctx->ws_running) ignore(rcl_trigger_guard_condition(&ctx->ws_wake));
}

/* ---- The wait thread ---- */

static rcl_ret_t take_totals(rclem_slot *s, int64_t t[2]);

/* The wait thread failed (ws_lock held): wake every task parked on a member, client calls included.
 * Their next park fails with ws_error (rclem_slot_park). */
static void ws_fail_members(rclem_ctx *ctx) {
  for (rclem_slot *s = ctx->ws_members; s; s = s->ws_next) {
    s->watched = false;
    rclem_notify(&s->wake);
    pthread_mutex_lock(&s->calls_lock);
    for (rclem_call *c = s->calls; c; c = c->next) claim_and_complete(&c->waiter, RCLEM_OK);
    pthread_mutex_unlock(&s->calls_lock);
  }
}

/* The wait thread failed (ws_lock held): record why and stop serving. */
static void ws_record_failure(rclem_ctx *ctx, const char *what) {
  snprintf(ctx->ws_error, sizeof ctx->ws_error, "%s: %s", what,
           rcutils_error_is_set() ? rcutils_get_error_string().str : "unknown error");
  rcutils_reset_error();
  atomic_store(&ctx->ws_failed, 1);
  ws_fail_members(ctx);
}

/* The wait thread, ws_lock held, so no closer can finalize the event (it waits in ws_leave): take
 * an event's totals into its stash. 1 when the stash changed, 0 when not, -1 when rcl_take_event
 * failed. */
static int stash_event(rclem_slot *s) {
  int64_t t[2];
  rcl_ret_t r = take_totals(s, t);
  if (r == RCL_RET_EVENT_TAKE_FAILED) {
    rcutils_reset_error();
    return 0;
  }
  if (r != RCL_RET_OK) return -1;
  pthread_mutex_lock(&s->calls_lock);
  bool moved = !s->event_stashed || memcmp(s->event_stash, t, sizeof t) != 0;
  memcpy(s->event_stash, t, sizeof s->event_stash);
  s->event_stashed = true;
  pthread_mutex_unlock(&s->calls_lock);
  return moved;
}

static bool offered_kind(int32_t kind) { return kind <= RCLEM_EV_OFFERED_INCOMPATIBLE; }

/* An event that may make rcl_wait return at once with nothing ready: its parent subscription is
 * not in the wait set, so the parent's unread data shows only through the event's
 * StatusCondition. */
static bool may_spin(rclem_slot *s) {
  return atomic_load(&s->kind) == RCLEM_EVENT && !offered_kind(s->event_kind) &&
         !s->parent->watched;
}

static bool nothing_ready(const rcl_wait_set_t *ws) {
  for (size_t k = 0; k < ws->size_of_guard_conditions; k++)
    if (ws->guard_conditions[k]) return false;
  for (size_t k = 0; k < ws->size_of_subscriptions; k++)
    if (ws->subscriptions[k]) return false;
  for (size_t k = 0; k < ws->size_of_services; k++)
    if (ws->services[k]) return false;
  for (size_t k = 0; k < ws->size_of_clients; k++)
    if (ws->clients[k]) return false;
  for (size_t k = 0; k < ws->size_of_timers; k++)
    if (ws->timers[k]) return false;
  for (size_t k = 0; k < ws->size_of_events; k++)
    if (ws->events[k]) return false;
  return true;
}

static int64_t now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static void *wait_main(void *arg) {
  rclem_ctx *ctx = arg;
  rcl_allocator_t alloc = rcl_get_default_allocator();
  size_t cap = 0;
  int64_t *handles = NULL;
  /* After a wait that returned with nothing ready, the events that may_spin sit out until polled_at
   * and are polled then (see "qos event" in rcl_shim.h). */
  int64_t polled_at = 0;
  /* A second wait in the window that also returned with nothing ready: the events that sit out were
   * not the cause, so until polled_at the wait holds only the guard condition and timers, which
   * no StatusCondition backs. That bounds any other immediate-return loop to the window. */
  bool narrowed = false;
  bool failed = false;
  pthread_mutex_lock(&ctx->ws_lock);
  while (!atomic_load(&ctx->shutdown)) {
    if (polled_at && now_ns() >= polled_at) {
      polled_at = 0;
      narrowed = false;
      for (rclem_slot *s = ctx->ws_members; s && !failed; s = s->ws_next) {
        if (!may_spin(s)) continue;
        int moved = stash_event(s);
        if (moved < 0) failed = true;
        if (moved > 0) notify_ready(s);
      }
      if (failed) {
        ws_record_failure(ctx, "rcl_take_event");
        break;
      }
    }
    /* Snapshot the watched members (a slot is watched only while a task is parked on it) and every
     * event slot (see "qos event" in rcl_shim.h). */
    size_t n = 0, nsub = 0, nsrv = 0, ncli = 0, ntim = 0, nevt = 0;
    for (rclem_slot *s = ctx->ws_members; s; s = s->ws_next) {
      if (!s->watched && atomic_load(&s->kind) != RCLEM_EVENT) continue;
      if (polled_at && may_spin(s)) continue;
      if (narrowed && atomic_load(&s->kind) != RCLEM_TIMER) continue;
      if (n == cap) {
        cap = cap ? cap * 2 : 16;
        handles = realloc(handles, cap * sizeof *handles);
      }
      handles[n++] = handle_of(s);
      switch (atomic_load(&s->kind)) {
        case RCLEM_SUBSCRIPTION: nsub++; break;
        case RCLEM_SERVICE: nsrv++; break;
        case RCLEM_CLIENT: ncli++; break;
        case RCLEM_TIMER: ntim++; break;
        case RCLEM_EVENT: nevt++; break;
        default: break;
      }
    }
    ctx->ws_in_wait = true;
    /* Build the wait set while still holding ws_lock: closers wait for ws_in_wait to clear before
     * finalizing a member, so every pointer added here stays valid through rcl_wait. */
    rcl_ret_t r = rcl_wait_set_resize(&ctx->ws, nsub, 1, ntim, ncli, nsrv, nevt);
    if (r == RCL_RET_OK) r = rcl_wait_set_clear(&ctx->ws);
    if (r == RCL_RET_OK) r = rcl_wait_set_add_guard_condition(&ctx->ws, &ctx->ws_wake, NULL);
    for (size_t i = 0; i < n && r == RCL_RET_OK; i++) {
      rclem_slot *s = lookup(handles[i]);
      if (!s) continue;
      switch (atomic_load(&s->kind)) {
        case RCLEM_SUBSCRIPTION:
          r = rcl_wait_set_add_subscription(&ctx->ws, &s->rcl.subscription, NULL);
          break;
        case RCLEM_SERVICE: r = rcl_wait_set_add_service(&ctx->ws, &s->rcl.service, NULL); break;
        case RCLEM_CLIENT: r = rcl_wait_set_add_client(&ctx->ws, &s->rcl.client, NULL); break;
        case RCLEM_TIMER: r = rcl_wait_set_add_timer(&ctx->ws, &s->rcl.timer, NULL); break;
        case RCLEM_EVENT: r = rcl_wait_set_add_event(&ctx->ws, &s->rcl.event, NULL); break;
        default: break;
      }
    }
    int64_t timeout = polled_at ? polled_at - now_ns() : -1;
    pthread_mutex_unlock(&ctx->ws_lock);
    if (r == RCL_RET_OK) r = rcl_wait(&ctx->ws, timeout < 0 && polled_at ? 0 : timeout);
    pthread_mutex_lock(&ctx->ws_lock);
    ctx->ws_in_wait = false;
    ctx->ws_epoch++;
    pthread_cond_broadcast(&ctx->ws_cond);
    if (r != RCL_RET_OK && r != RCL_RET_TIMEOUT) {
      ws_record_failure(ctx, "rcl_wait");
      break;
    }
    if (r == RCL_RET_OK && nothing_ready(&ctx->ws)) {
      if (polled_at) {
        narrowed = true;
      } else {
        polled_at = now_ns() + RCLEM_EVENT_POLL_MS * 1000000;
      }
    }
    /* Ready entities: stop watching and notify, timers first. The runtime resumes tasks in the order
     * of their completions, so a timer runs before the subscriptions that were ready with it.
     * Entries are re-checked by handle, so a member that was closed meanwhile is skipped. */
    for (int timers = 1; timers >= 0 && !failed; timers--) {
      for (size_t i = 0; i < n; i++) {
        rclem_slot *s = lookup(handles[i]);
        if (!s || !s->ws_member || (atomic_load(&s->kind) == RCLEM_TIMER) != timers) continue;
        bool ready = false;
        for (size_t k = 0; k < ctx->ws.size_of_subscriptions && !ready; k++)
          ready = ctx->ws.subscriptions[k] == &s->rcl.subscription;
        for (size_t k = 0; k < ctx->ws.size_of_services && !ready; k++)
          ready = ctx->ws.services[k] == &s->rcl.service;
        for (size_t k = 0; k < ctx->ws.size_of_clients && !ready; k++)
          ready = ctx->ws.clients[k] == &s->rcl.client;
        for (size_t k = 0; k < ctx->ws.size_of_timers && !ready; k++)
          ready = ctx->ws.timers[k] == &s->rcl.timer;
        for (size_t k = 0; k < ctx->ws.size_of_events && !ready; k++)
          ready = ctx->ws.events[k] == &s->rcl.event;
        if (!ready) continue;
        if (atomic_load(&s->kind) == RCLEM_EVENT && stash_event(s) < 0) {
          ws_record_failure(ctx, "rcl_take_event");
          failed = true;
          break;
        }
        s->watched = false;
        notify_ready(s);
      }
    }
    if (failed) break;
  }
  pthread_mutex_unlock(&ctx->ws_lock);
  free(handles);
  (void)alloc;
  return NULL;
}

/* Runtime thread. Starts the wait thread once per context. */
static int32_t wait_thread_start(rclem_ctx *ctx) {
  if (ctx->ws_running) return RCLEM_OK;
  ctx->ws_wake = rcl_get_zero_initialized_guard_condition();
  if (rcl_guard_condition_init(&ctx->ws_wake, &ctx->rcl,
                               rcl_guard_condition_get_default_options()) != RCL_RET_OK)
    return fail_rcl("rcl_guard_condition_init");
  ctx->ws = rcl_get_zero_initialized_wait_set();
  if (rcl_wait_set_init(&ctx->ws, 0, 1, 0, 0, 0, 0, &ctx->rcl, rcl_get_default_allocator()) !=
      RCL_RET_OK) {
    ignore(rcl_guard_condition_fini(&ctx->ws_wake));
    return fail_rcl("rcl_wait_set_init");
  }
  ctx->ws_running = true;
  if (pthread_create(&ctx->ws_thread, NULL, wait_main, ctx) != 0) {
    ctx->ws_running = false;
    ignore(rcl_wait_set_fini(&ctx->ws));
    ignore(rcl_guard_condition_fini(&ctx->ws_wake));
    return fail_msg("pthread_create: wait thread");
  }
  return RCLEM_OK;
}

/* Runtime thread, once ctx->shutdown is set: ends the wait loop, joins and finalizes. */
static void wait_thread_stop(rclem_ctx *ctx) {
  if (!ctx->ws_running) return;
  ignore(rcl_trigger_guard_condition(&ctx->ws_wake));
  pthread_join(ctx->ws_thread, NULL);
  ctx->ws_running = false;
  ignore(rcl_wait_set_fini(&ctx->ws));
  ignore(rcl_guard_condition_fini(&ctx->ws_wake));
}

static void ws_join(rclem_ctx *ctx, rclem_slot *s) {
  pthread_mutex_lock(&ctx->ws_lock);
  s->ws_member = true;
  s->ws_next = ctx->ws_members;
  ctx->ws_members = s;
  pthread_mutex_unlock(&ctx->ws_lock);
}

/* Runtime thread: leave the wait set and wait until the wait thread has left the rcl_wait whose
 * snapshot may hold the entity. The epoch, not ws_in_wait: the wait thread may already be back in
 * rcl_wait (without the entity, with nothing to wake it) when this thread gets ws_lock again. */
static void ws_leave(rclem_ctx *ctx, rclem_slot *s) {
  pthread_mutex_lock(&ctx->ws_lock);
  for (rclem_slot **p = &ctx->ws_members; *p; p = &(*p)->ws_next) {
    if (*p == s) {
      *p = s->ws_next;
      break;
    }
  }
  s->ws_member = s->watched = false;
  if (ctx->ws_running && ctx->ws_in_wait) {
    uint64_t epoch = ctx->ws_epoch;
    ignore(rcl_trigger_guard_condition(&ctx->ws_wake)); /* returns promptly */
    while (ctx->ws_epoch == epoch) pthread_cond_wait(&ctx->ws_cond, &ctx->ws_lock);
  }
  pthread_mutex_unlock(&ctx->ws_lock);
}

/* park's arm_after for wait-set entities: watch, and make the wait thread rebuild. If the wait thread
 * has failed, nobody will look: pending makes park complete the task, and its next park fails. */
static void arm_wait_set(rclem_slot *s, em_task *task) {
  (void)task;
  pthread_mutex_lock(&s->ctx->ws_lock);
  s->watched = true;
  if (atomic_load(&s->ctx->ws_failed)) atomic_store(&s->wake.pending, 1);
  pthread_mutex_unlock(&s->ctx->ws_lock);
  ignore(rcl_trigger_guard_condition(&s->ctx->ws_wake));
}

/* ---- rmw callbacks (DDS threads): signal only ---- */

static void on_rmw_event(const void *user_data, size_t number_of_events) {
  (void)number_of_events; /* a hint: the waiter takes until empty */
  int64_t h = (int64_t)(intptr_t)user_data;
  rclem_slot *s = slot_at(h);
  if (!s) return;
  atomic_fetch_add(&s->cb_busy, 1);
  if (lookup(h) == s && !atomic_load(&s->closed)) notify_ready(s); /* else closed or freed */
  atomic_fetch_sub(&s->cb_busy, 1);
}

/* ---- Context ---- */

void *rclem_context_new(int32_t executor) {
  rclem_ctx *ctx = calloc(1, sizeof *ctx);
  if (!ctx) return NULL;
  ctx->executor = executor == RCLEM_WAITSET ? RCLEM_WAITSET : RCLEM_EVENTS;
  ctx->rcl = rcl_get_zero_initialized_context();
  ctx->init_options = rcl_get_zero_initialized_init_options();
  pthread_mutex_init(&ctx->ws_lock, NULL);
  pthread_cond_init(&ctx->ws_cond, NULL);
  ctx->argv = calloc(1, sizeof *ctx->argv);
  ctx->argv[ctx->argc++] = strdup("emela");
  return ctx;
}

void rclem_context_arg(void *p, const char *arg) {
  rclem_ctx *ctx = p;
  ctx->argv = realloc(ctx->argv, (size_t)(ctx->argc + 1) * sizeof *ctx->argv);
  ctx->argv[ctx->argc++] = strdup(arg);
}

/* ---- Logging: process-wide in rcutils, so configured by the first live context and finalized by
 * the last. rcl_logging_configure reads `--log-level` from that context's
 * arguments and sets up stdout, the logging library and `/rosout`. Each node then gets its /rosout
 * publisher from rclem_node_open (rcl_node_init no longer opens it).
 *
 * rcl and rmw log from their own threads too, and the rosout handler's table of publishers is not
 * thread-safe, so every output, every change to that table, and configure and fini (which create
 * and free it) hold `output_lock`, as rclcpp holds its global logging mutex. It is recursive
 * because opening a /rosout publisher logs. ---- */

static int logging_users; /* guarded by output_lock */
static pthread_mutex_t output_lock;
static pthread_once_t output_lock_once = PTHREAD_ONCE_INIT;

static void output_lock_init(void) {
  pthread_mutexattr_t attr;
  pthread_mutexattr_init(&attr);
  pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
  pthread_mutex_init(&output_lock, &attr);
  pthread_mutexattr_destroy(&attr);
}

static void output_hold(void) {
  pthread_once(&output_lock_once, output_lock_init);
  pthread_mutex_lock(&output_lock);
}

static void output_release(void) { pthread_mutex_unlock(&output_lock); }

static void locked_output(const rcutils_log_location_t *location, int severity, const char *name,
                          rcutils_time_point_value_t timestamp, const char *format, va_list *args) {
  output_hold();
  rcl_logging_multiple_output_handler(location, severity, name, timestamp, format, args);
  output_release();
}

/* A failed configure may have set up part of logging already; fini undoes that part. */
static bool logging_acquire(rclem_ctx *ctx) {
  bool ok = true;
  output_hold();
  if (logging_users == 0) {
    rcl_allocator_t alloc = rcl_get_default_allocator();
    ok = rcl_logging_configure_with_output_handler(&ctx->rcl.global_arguments, &alloc,
                                                   locked_output) == RCL_RET_OK;
    if (!ok) {
      fail_rcl("rcl_logging_configure");
      ignore(rcl_logging_fini());
      rcutils_reset_error();
    }
  }
  if (ok) logging_users++;
  output_release();
  return ok;
}

static void logging_release(void) {
  output_hold();
  if (--logging_users == 0 && rcl_logging_fini() != RCL_RET_OK) rcutils_reset_error();
  output_release();
}

char *rclem_node_logger_name(int64_t h) {
  rclem_slot *s = lookup(h);
  const char *name =
      s && atomic_load(&s->kind) == RCLEM_NODE ? rcl_node_get_logger_name(&s->rcl.node) : NULL;
  return strdup(name ? name : "");
}

void rclem_log(const char *logger, int32_t severity, const char *message) {
  static const rcutils_log_location_t location = {"", "", 0};
  rcutils_log(&location, severity, logger, "%s", message);
}

/* Fails only on an invalid level or out of memory; Log.code gives only valid levels. */
void rclem_log_set_level(const char *logger, int32_t level) {
  output_hold();
  if (rcutils_logging_set_logger_level(logger, level) != RCUTILS_RET_OK) rcutils_reset_error();
  output_release();
}

/* On failure, everything acquired so far is released in reverse order, so the caller only frees. */
bool rclem_context_start(void *p) {
  rclem_ctx *ctx = p;
  rcl_allocator_t alloc = rcl_get_default_allocator();
  tl_error[0] = '\0';
  if (rcl_init_options_init(&ctx->init_options, alloc) != RCL_RET_OK)
    return fail_rcl("rcl_init_options_init"), false;
  if (rcl_init(ctx->argc, (char const *const *)ctx->argv, &ctx->init_options, &ctx->rcl) !=
      RCL_RET_OK) {
    fail_rcl("rcl_init");
    goto fini_options;
  }
  if (!logging_acquire(ctx)) goto shutdown_rcl;
  if (rcl_clock_init(RCL_STEADY_TIME, &ctx->steady_clock, &alloc) != RCL_RET_OK) {
    fail_rcl("rcl_clock_init");
    goto release_logging;
  }
  if (ctx->executor == RCLEM_WAITSET && wait_thread_start(ctx) != RCLEM_OK) goto fini_clock;
  if (!signals_attach(ctx)) goto stop_wait_thread;
  ctx->started = true;
  return true;
stop_wait_thread:
  atomic_store(&ctx->shutdown, 1);
  wait_thread_stop(ctx);
fini_clock:
  ignore(rcl_clock_fini(&ctx->steady_clock));
release_logging:
  logging_release();
shutdown_rcl:
  ignore(rcl_shutdown(&ctx->rcl));
  ignore(rcl_context_fini(&ctx->rcl));
fini_options:
  ignore(rcl_init_options_fini(&ctx->init_options));
  return false;
}

void rclem_context_free(void *p) {
  rclem_ctx *ctx = p;
  if (!ctx) return;
  for (int i = 0; i < ctx->argc; i++) free(ctx->argv[i]);
  free(ctx->argv);
  pthread_mutex_destroy(&ctx->ws_lock);
  pthread_cond_destroy(&ctx->ws_cond);
  free(ctx);
}

/* The release of `Rcl`: every node and entity inside has already been released. */
void rclem_context_close(void *p) {
  rclem_ctx *ctx = p;
  signals_detach(ctx);
  request_shutdown(ctx); /* ends the wait loop; resolves a pending wait_for_shutdown */
  wait_thread_stop(ctx);
  ignore(rcl_clock_fini(&ctx->steady_clock));
  ignore(rcl_shutdown(&ctx->rcl));
  logging_release();
  ignore(rcl_context_fini(&ctx->rcl));
  ignore(rcl_init_options_fini(&ctx->init_options));
  rclem_context_free(ctx);
}

void rclem_context_shutdown(void *p) { request_shutdown(p); }

bool rclem_context_is_shutdown(void *p) { return atomic_load(&((rclem_ctx *)p)->shutdown) != 0; }

void rclem_context_park(void *p, em_task *task) {
  rclem_ctx *ctx = p;
  /* Shutdown is what this waits for, so "closed" here means "already happened". */
  if (atomic_load(&ctx->shutdown)) {
    em_complete_int(task, RCLEM_OK);
    return;
  }
  if (atomic_load(&ctx->shutdown_wake.task)) { /* another task waits already (see park_on) */
    park_polling(task, shutdown_extra_cb, ctx);
    return;
  }
  static atomic_int never_closed; /* the waiter is completed by request_shutdown instead */
  park_on(&ctx->shutdown_wake, &never_closed, task, NULL, NULL, NULL);
  if (atomic_load(&ctx->shutdown)) claim_and_complete(&ctx->shutdown_wake, RCLEM_OK);
}

/* ---- Nodes ---- */

int64_t rclem_node_open(void *p, const char *name, const char *namespace_) {
  rclem_ctx *ctx = p;
  if (atomic_load(&ctx->shutdown)) return set_status(RCLEM_SHUTDOWN), 0;
  rclem_slot *s = slot_alloc(ctx, RCLEM_NODE);
  if (!s) return fail_msg("out of slots"), 0;
  s->rcl.node = rcl_get_zero_initialized_node();
  rcl_node_options_t opts = rcl_node_get_default_options();
  if (rcl_node_init(&s->rcl.node, name, namespace_, &ctx->rcl, &opts) != RCL_RET_OK) {
    fail_rcl("rcl_node_init");
    slot_free(s);
    return 0;
  }
  if (rcl_logging_rosout_enabled() && opts.enable_rosout) {
    output_hold();
    rcl_ret_t r = rcl_logging_rosout_init_publisher_for_node(&s->rcl.node);
    output_release();
    if (r != RCL_RET_OK) {
      fail_rcl("rcl_logging_rosout_init_publisher_for_node");
      ignore(rcl_node_fini(&s->rcl.node));
      slot_free(s);
      return 0;
    }
  }
  return handle_of(s);
}

static void close_slot(int64_t h, bool final);

/* rcl needs every entity finalized before its node. Entities opened by value (the Ros layer) may
 * still be open when a node's with ends early, for instance when the run is interrupted; close them
 * here. Entity handlers have already closed theirs. Runtime thread, like every open and close. */
static void close_children(rclem_slot *node) {
  pthread_mutex_lock(&table.lock);
  uint32_t used = table.used;
  pthread_mutex_unlock(&table.lock);
  for (uint32_t i = 0; i < used; i++) {
    rclem_slot *c = &atomic_load(&table.chunks[i / RCLEM_CHUNK])[i % RCLEM_CHUNK];
    int kind = atomic_load(&c->kind);
    if (kind != RCLEM_FREE && kind != RCLEM_NODE && c->node == node) close_slot(handle_of(c), true);
  }
}

void rclem_node_close(int64_t h) {
  rclem_slot *s = lookup(h);
  if (!s || atomic_load(&s->kind) != RCLEM_NODE) return;
  close_children(s);
  if (rcl_logging_rosout_enabled()) {
    output_hold();
    if (rcl_logging_rosout_fini_publisher_for_node(&s->rcl.node) != RCL_RET_OK) rcutils_reset_error();
    output_release();
  }
  ignore(rcl_node_fini(&s->rcl.node));
  slot_free(s);
}

static rclem_slot *node_at(int64_t h) {
  rclem_slot *s = lookup(h);
  return s && atomic_load(&s->kind) == RCLEM_NODE ? s : NULL;
}

char *rclem_node_name(int64_t h) {
  rclem_slot *s = node_at(h);
  const char *name = s ? rcl_node_get_name(&s->rcl.node) : NULL;
  return strdup(name ? name : "");
}

char *rclem_node_namespace(int64_t h) {
  rclem_slot *s = node_at(h);
  const char *ns = s ? rcl_node_get_namespace(&s->rcl.node) : NULL;
  return strdup(ns ? ns : "");
}

char *rclem_node_resolve_name(int64_t h, const char *name, bool is_service) {
  rclem_slot *s = node_at(h);
  if (!s) return fail_msg("stale node handle"), strdup("");
  char *out = NULL;
  rcl_allocator_t alloc = rcl_get_default_allocator();
  if (rcl_node_resolve_name(&s->rcl.node, name, alloc, is_service, false, &out) != RCL_RET_OK) {
    fail_rcl("rcl_node_resolve_name");
    return strdup("");
  }
  char *copy = strdup(out);
  alloc.deallocate(out, alloc.state);
  return copy;
}

/* ---- Parameter overrides, encoded for Params.decode (src/rcl/params.emel) ---- */

/* CDR_LE as Rcl.Cdr writes it: alignment counts from the end of the 4-byte encapsulation header. */
_Static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "values are copied as CDR_LE");

typedef struct cdr_out {
  uint8_t *data;
  size_t len, cap;
  bool failed;
} cdr_out;

static void cdr_put(cdr_out *o, const void *p, size_t n) {
  if (o->failed || n == 0) return;
  if (o->len + n > o->cap) {
    size_t cap = o->cap ? o->cap * 2 : 256;
    while (cap < o->len + n) cap *= 2;
    uint8_t *d = realloc(o->data, cap);
    if (!d) {
      o->failed = true;
      return;
    }
    o->data = d;
    o->cap = cap;
  }
  memcpy(o->data + o->len, p, n);
  o->len += n;
}

static void cdr_align(cdr_out *o, size_t n) {
  static const uint8_t zeros[8] = {0};
  size_t off = o->len - 4;
  cdr_put(o, zeros, (n - off % n) % n);
}

static void cdr_bool(cdr_out *o, bool v) {
  uint8_t b = v ? 1 : 0;
  cdr_put(o, &b, 1);
}

static void cdr_i32(cdr_out *o, int32_t v) {
  cdr_align(o, 4);
  cdr_put(o, &v, sizeof v);
}

static void cdr_i64(cdr_out *o, int64_t v) {
  cdr_align(o, 8);
  cdr_put(o, &v, sizeof v);
}

static void cdr_f64(cdr_out *o, double v) {
  cdr_align(o, 8);
  cdr_put(o, &v, sizeof v);
}

static void cdr_string(cdr_out *o, const char *s) {
  size_t n = strlen(s) + 1;
  cdr_i32(o, (int32_t)n);
  cdr_put(o, s, n);
}

/* The rcl_interfaces/msg/ParameterType number of a value; 0 for byte arrays, which rcl's YAML
 * parser never produces and Params leaves out. */
static int32_t param_kind(const rcl_variant_t *v) {
  if (v->bool_value) return 1;
  if (v->integer_value) return 2;
  if (v->double_value) return 3;
  if (v->string_value) return 4;
  if (v->bool_array_value) return 6;
  if (v->integer_array_value) return 7;
  if (v->double_array_value) return 8;
  if (v->string_array_value) return 9;
  return 0;
}

static void cdr_param(cdr_out *o, const char *name, const rcl_variant_t *v) {
  int32_t kind = param_kind(v);
  cdr_string(o, name);
  cdr_i32(o, kind);
  switch (kind) {
  case 1: cdr_bool(o, *v->bool_value); break;
  case 2: cdr_i64(o, *v->integer_value); break;
  case 3: cdr_f64(o, *v->double_value); break;
  case 4: cdr_string(o, v->string_value); break;
  case 6:
    cdr_i32(o, (int32_t)v->bool_array_value->size);
    for (size_t i = 0; i < v->bool_array_value->size; i++) cdr_bool(o, v->bool_array_value->values[i]);
    break;
  case 7:
    cdr_i32(o, (int32_t)v->integer_array_value->size);
    for (size_t i = 0; i < v->integer_array_value->size; i++)
      cdr_i64(o, v->integer_array_value->values[i]);
    break;
  case 8:
    cdr_i32(o, (int32_t)v->double_array_value->size);
    for (size_t i = 0; i < v->double_array_value->size; i++)
      cdr_f64(o, v->double_array_value->values[i]);
    break;
  case 9:
    cdr_i32(o, (int32_t)v->string_array_value->size);
    for (size_t i = 0; i < v->string_array_value->size; i++)
      cdr_string(o, v->string_array_value->data[i]);
    break;
  default: break;
  }
}

/* The node's fully qualified name (after __ns and __node remapping), then every section of the
 * context's overrides with its node name as rcl keeps it. Matching is Params.resolve's. */
em_bytes rclem_node_params(int64_t h) {
  rclem_slot *s = lookup(h);
  if (!s || atomic_load(&s->kind) != RCLEM_NODE) return no_bytes(fail_msg("stale node handle"));
  rcl_params_t *params = NULL;
  if (rcl_arguments_get_param_overrides(&s->ctx->rcl.global_arguments, &params) != RCL_RET_OK)
    return no_bytes(fail_rcl("rcl_arguments_get_param_overrides"));
  static const uint8_t header[4] = {0, 1, 0, 0};
  cdr_out o = {0};
  cdr_put(&o, header, sizeof header);
  cdr_string(&o, rcl_node_get_fully_qualified_name(&s->rcl.node));
  size_t nodes = params ? params->num_nodes : 0;
  cdr_i32(&o, (int32_t)nodes);
  for (size_t i = 0; i < nodes; i++) {
    const rcl_node_params_t *np = &params->params[i];
    int32_t n = 0;
    for (size_t j = 0; j < np->num_params; j++) n += param_kind(&np->parameter_values[j]) != 0;
    cdr_string(&o, params->node_names[i]);
    cdr_i32(&o, n);
    for (size_t j = 0; j < np->num_params; j++)
      if (param_kind(&np->parameter_values[j]))
        cdr_param(&o, np->parameter_names[j], &np->parameter_values[j]);
  }
  if (params) rcl_yaml_node_struct_fini(params);
  if (o.failed) {
    free(o.data);
    return no_bytes(fail_msg("out of memory encoding parameter overrides"));
  }
  return (em_bytes){o.data, o.len}; /* ownership passes to the runtime */
}

/* ---- Type support by name: "pkg/msg/Name", "pkg/srv/Name" (as `ros2 topic` finds it) ---- */

static void *typesupport_symbol(const char *library_suffix, const char *type_name,
                                const char *symbol_kind, const char *name_suffix) {
  char pkg[256], kind[32], name[256];
  if (sscanf(type_name, "%255[^/]/%31[^/]/%255s", pkg, kind, name) != 3) {
    fail_msg("bad interface type name `%s` (want pkg/msg/Name or pkg/srv/Name)", type_name);
    return NULL;
  }
  char lib[600], sym[1000];
  snprintf(lib, sizeof lib, "lib%s__%s.so", pkg, library_suffix);
  snprintf(sym, sizeof sym, "%s__get_%s_type_support_handle__%s__%s__%s%s", library_suffix,
           symbol_kind, pkg, kind, name, name_suffix);
  void *dl = dlopen(lib, RTLD_NOW | RTLD_GLOBAL); /* kept open for the life of the process */
  if (!dl) {
    fail_msg("dlopen %s: %s", lib, dlerror());
    return NULL;
  }
  void *f = dlsym(dl, sym);
  if (!f) fail_msg("dlsym %s: %s", sym, dlerror());
  return f;
}

static const rosidl_message_type_support_t *message_types(const char *type_name, const char *sfx) {
  typedef const rosidl_message_type_support_t *(*get_fn)(void);
  get_fn f = (get_fn)typesupport_symbol("rosidl_typesupport_c", type_name, "message", sfx);
  return f ? f() : NULL;
}

static bool service_types(const char *type_name, rclem_srv_types *out) {
  typedef const rosidl_service_type_support_t *(*get_srv)(void);
  get_srv f = (get_srv)typesupport_symbol("rosidl_typesupport_c", type_name, "service", "");
  if (!f || !(out->service = f())) return false;
  if (!(out->request = message_types(type_name, "_Request"))) return false;
  if (!(out->response = message_types(type_name, "_Response"))) return false;
  const rosidl_service_type_support_t *intro =
    get_service_typesupport_handle(out->service, "rosidl_typesupport_introspection_c");
  if (!intro) return fail_rcl("introspection type support"), false;
  const rosidl_typesupport_introspection_c__ServiceMembers *m = intro->data;
  out->request_members = m->request_members_;
  out->response_members = m->response_members_;
  return true;
}

/* ms < 0 is infinite. */
static rmw_time_t time_of(int64_t ms) {
  if (ms < 0) return (rmw_time_t)RMW_DURATION_INFINITE;
  return (rmw_time_t){(uint64_t)(ms / 1000), (uint64_t)(ms % 1000) * 1000000u};
}

/* The whole profile from the arguments: no field is left to an rmw default. A time of 0 and a
 * KeepLast depth of 0 are refused here too (Qos.check refuses them first), because rmw would read
 * them as its default. */
static bool qos_of(int32_t history, int32_t depth, int32_t reliability, int32_t durability,
                   int64_t deadline_ms, int64_t lifespan_ms, int32_t liveliness, int64_t lease_ms,
                   rmw_qos_profile_t *q) {
  if (deadline_ms == 0 || lifespan_ms == 0 || lease_ms == 0)
    return fail_msg("a QoS time of 0 means the rmw default; use a positive time or infinite"), false;
  if (history == 0 && depth <= 0)
    return fail_msg("a KeepLast depth of %d: rmw reads 0 as its default", depth), false;
  if (liveliness != 1 && liveliness != 3) return fail_msg("unknown liveliness code %d", liveliness), false;
  memset(q, 0, sizeof *q);
  q->history = history ? RMW_QOS_POLICY_HISTORY_KEEP_ALL : RMW_QOS_POLICY_HISTORY_KEEP_LAST;
  q->depth = (size_t)(depth > 0 ? depth : 0);
  q->reliability =
    reliability ? RMW_QOS_POLICY_RELIABILITY_BEST_EFFORT : RMW_QOS_POLICY_RELIABILITY_RELIABLE;
  q->durability =
    durability ? RMW_QOS_POLICY_DURABILITY_TRANSIENT_LOCAL : RMW_QOS_POLICY_DURABILITY_VOLATILE;
  q->deadline = time_of(deadline_ms);
  q->lifespan = time_of(lifespan_ms);
  q->liveliness = liveliness == 3 ? RMW_QOS_POLICY_LIVELINESS_MANUAL_BY_TOPIC
                                  : RMW_QOS_POLICY_LIVELINESS_AUTOMATIC;
  q->liveliness_lease_duration = time_of(lease_ms);
  q->avoid_ros_namespace_conventions = false;
  return true;
}

static rclem_slot *entity_slot(int64_t node_h, rclem_kind kind) {
  rclem_slot *node = lookup(node_h);
  if (!node || atomic_load(&node->kind) != RCLEM_NODE) return fail_msg("stale node handle"), NULL;
  if (atomic_load(&node->ctx->shutdown)) return set_status(RCLEM_SHUTDOWN), NULL;
  rclem_slot *s = slot_alloc(node->ctx, kind);
  if (!s) return fail_msg("out of slots"), NULL;
  s->node = node;
  return s;
}

/* After the slot is complete: register the rmw callback (Events), or join the wait set. The
 * setter may run the callback synchronously on this thread; it only sets `pending`. */
typedef rcl_ret_t (*set_cb_fn)(const void *entity, rcl_event_callback_t cb, const void *user);

static int32_t attach_readiness(rclem_slot *s, set_cb_fn set_cb, const void *entity) {
  rclem_ctx *ctx = s->ctx;
  if (ctx->executor == RCLEM_EVENTS) {
    rcl_ret_t r = set_cb(entity, on_rmw_event, (const void *)(intptr_t)handle_of(s));
    if (r == RCL_RET_OK) {
      s->readiness = RCLEM_BY_RMW;
      return RCLEM_OK;
    }
    if (r != RCL_RET_UNSUPPORTED) return fail_rcl("set on-new-data callback");
    rcutils_reset_error(); /* unsupported by this RMW: this entity alone uses the wait set */
    if (wait_thread_start(ctx) != RCLEM_OK) return RCLEM_ERROR;
  }
  s->readiness = RCLEM_BY_WAIT_SET;
  ws_join(ctx, s);
  return RCLEM_OK;
}

static rcl_ret_t set_sub_cb(const void *e, rcl_event_callback_t cb, const void *u) {
  return rcl_subscription_set_on_new_message_callback(e, cb, u);
}
static rcl_ret_t set_srv_cb(const void *e, rcl_event_callback_t cb, const void *u) {
  return rcl_service_set_on_new_request_callback(e, cb, u);
}
static rcl_ret_t set_cli_cb(const void *e, rcl_event_callback_t cb, const void *u) {
  return rcl_client_set_on_new_response_callback(e, cb, u);
}
static rcl_ret_t set_evt_cb(const void *e, rcl_event_callback_t cb, const void *u) {
  return rcl_event_set_callback(e, cb, u);
}

int64_t rclem_publisher_open(int64_t node_h, const char *topic, const char *type_name,
                             int32_t history, int32_t depth, int32_t reliability,
                             int32_t durability, int64_t deadline_ms,
                             int64_t lifespan_ms, int32_t liveliness, int64_t lease_ms) {
  rclem_slot *s = entity_slot(node_h, RCLEM_PUBLISHER);
  if (!s) return 0;
  if (!(s->msg_types = message_types(type_name, ""))) return slot_free(s), 0;
  s->rcl.publisher = rcl_get_zero_initialized_publisher();
  rcl_publisher_options_t opts = rcl_publisher_get_default_options();
  if (!qos_of(history, depth, reliability, durability, deadline_ms, lifespan_ms, liveliness,
              lease_ms, &opts.qos))
    return slot_free(s), 0;
  if (rcl_publisher_init(&s->rcl.publisher, &s->node->rcl.node, s->msg_types, topic, &opts) !=
      RCL_RET_OK) {
    fail_rcl("rcl_publisher_init");
    slot_free(s);
    return 0;
  }
  return handle_of(s);
}

/* rcl_subscription_init keeps `opts` by value once its node and topic name are valid, and then
 * finalizes it with the subscription or on its own failure. Before that it returns without
 * finalizing, so the topic name is resolved here first and `opts` is finalized on failures before
 * the call. */
static int64_t open_subscription(int64_t node_h, const char *topic, const char *type_name,
                                 rcl_subscription_options_t *opts) {
  rclem_slot *s = entity_slot(node_h, RCLEM_SUBSCRIPTION);
  if (!s) return ignore(rcl_subscription_options_fini(opts)), 0;
  char *resolved = NULL;
  if (rcl_node_resolve_name(&s->node->rcl.node, topic, opts->allocator, false, false, &resolved) !=
      RCL_RET_OK) {
    fail_rcl("topic name");
    ignore(rcl_subscription_options_fini(opts));
    slot_free(s);
    return 0;
  }
  opts->allocator.deallocate(resolved, opts->allocator.state);
  if (!(s->msg_types = message_types(type_name, ""))) {
    ignore(rcl_subscription_options_fini(opts));
    slot_free(s);
    return 0;
  }
  s->rcl.subscription = rcl_get_zero_initialized_subscription();
  if (rcl_subscription_init(&s->rcl.subscription, &s->node->rcl.node, s->msg_types, topic,
                            opts) != RCL_RET_OK) {
    fail_rcl("rcl_subscription_init");
    slot_free(s);
    return 0;
  }
  if (attach_readiness(s, set_sub_cb, &s->rcl.subscription) != RCLEM_OK) {
    ignore(rcl_subscription_fini(&s->rcl.subscription, &s->node->rcl.node));
    slot_free(s);
    return 0;
  }
  return handle_of(s);
}

int64_t rclem_subscription_open(int64_t node_h, const char *topic, const char *type_name,
                                int32_t history, int32_t depth, int32_t reliability,
                                int32_t durability, int64_t deadline_ms,
                                int64_t lifespan_ms, int32_t liveliness, int64_t lease_ms) {
  rcl_subscription_options_t opts = rcl_subscription_get_default_options();
  if (!qos_of(history, depth, reliability, durability, deadline_ms, lifespan_ms, liveliness,
              lease_ms, &opts.qos))
    return 0;
  return open_subscription(node_h, topic, type_name, &opts);
}

/* `params` holds the expression's parameters, each ending in a 0 byte. The filter is part of the
 * options, so no sample arrives unfiltered before it applies. */
int64_t rclem_filtered_subscription_open(int64_t node_h, const char *topic, const char *type_name,
                                         int32_t history, int32_t depth, int32_t reliability,
                                         int32_t durability, int64_t deadline_ms,
                                         int64_t lifespan_ms, int32_t liveliness, int64_t lease_ms,
                                         const char *expression, const uint8_t *params,
                                         size_t params_len) {
  const char *argv[RCLEM_MAX_FILTER_PARAMS];
  size_t argc = 0;
  for (size_t i = 0; i < params_len; i++) {
    if (i == 0 || params[i - 1] == 0) {
      if (argc == RCLEM_MAX_FILTER_PARAMS) {
        fail_msg("a content filter takes at most %d parameters", RCLEM_MAX_FILTER_PARAMS);
        return 0;
      }
      argv[argc++] = (const char *)params + i;
    }
  }
  if (params_len > 0 && params[params_len - 1] != 0) {
    fail_msg("content filter parameters must each end in a 0 byte");
    return 0;
  }
  rcl_subscription_options_t opts = rcl_subscription_get_default_options();
  if (!qos_of(history, depth, reliability, durability, deadline_ms, lifespan_ms, liveliness,
              lease_ms, &opts.qos))
    return 0;
  if (rcl_subscription_options_set_content_filter_options(expression, argc,
                                                          argc ? argv : NULL, &opts) !=
      RCL_RET_OK) {
    fail_rcl("content filter options");
    return 0;
  }
  return open_subscription(node_h, topic, type_name, &opts);
}

int64_t rclem_service_open(int64_t node_h, const char *name, const char *type_name,
                           int32_t history, int32_t depth, int32_t reliability,
                           int32_t durability, int64_t deadline_ms,
                           int64_t lifespan_ms, int32_t liveliness, int64_t lease_ms) {
  rclem_slot *s = entity_slot(node_h, RCLEM_SERVICE);
  if (!s) return 0;
  if (!service_types(type_name, &s->srv_types)) return slot_free(s), 0;
  s->rcl.service = rcl_get_zero_initialized_service();
  rcl_service_options_t opts = rcl_service_get_default_options();
  if (!qos_of(history, depth, reliability, durability, deadline_ms, lifespan_ms, liveliness,
              lease_ms, &opts.qos))
    return slot_free(s), 0;
  if (rcl_service_init(&s->rcl.service, &s->node->rcl.node, s->srv_types.service, name, &opts) !=
      RCL_RET_OK) {
    fail_rcl("rcl_service_init");
    slot_free(s);
    return 0;
  }
  if (attach_readiness(s, set_srv_cb, &s->rcl.service) != RCLEM_OK) {
    ignore(rcl_service_fini(&s->rcl.service, &s->node->rcl.node));
    slot_free(s);
    return 0;
  }
  return handle_of(s);
}

int64_t rclem_client_open(int64_t node_h, const char *name, const char *type_name,
                          int32_t history, int32_t depth, int32_t reliability,
                          int32_t durability, int64_t deadline_ms,
                          int64_t lifespan_ms, int32_t liveliness, int64_t lease_ms) {
  rclem_slot *s = entity_slot(node_h, RCLEM_CLIENT);
  if (!s) return 0;
  if (!service_types(type_name, &s->srv_types)) return slot_free(s), 0;
  s->rcl.client = rcl_get_zero_initialized_client();
  rcl_client_options_t opts = rcl_client_get_default_options();
  if (!qos_of(history, depth, reliability, durability, deadline_ms, lifespan_ms, liveliness,
              lease_ms, &opts.qos))
    return slot_free(s), 0;
  if (rcl_client_init(&s->rcl.client, &s->node->rcl.node, s->srv_types.service, name, &opts) !=
      RCL_RET_OK) {
    fail_rcl("rcl_client_init");
    slot_free(s);
    return 0;
  }
  if (attach_readiness(s, set_cli_cb, &s->rcl.client) != RCLEM_OK) {
    ignore(rcl_client_fini(&s->rcl.client, &s->node->rcl.node));
    slot_free(s);
    return 0;
  }
  return handle_of(s);
}

int64_t rclem_timer_open(int64_t node_h, int64_t period_ms) {
  rclem_slot *s = entity_slot(node_h, RCLEM_TIMER);
  if (!s) return 0;
  s->rcl.timer = rcl_get_zero_initialized_timer();
  if (rcl_timer_init2(&s->rcl.timer, &s->ctx->steady_clock, &s->ctx->rcl, period_ms * 1000000,
                      NULL, rcl_get_default_allocator(), true) != RCL_RET_OK) {
    fail_rcl("rcl_timer_init2");
    slot_free(s);
    return 0;
  }
  if (s->ctx->executor == RCLEM_EVENTS) {
    s->timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (s->timer_fd < 0) {
      fail_msg("timerfd_create: %s", strerror(errno));
      ignore(rcl_timer_fini(&s->rcl.timer));
      slot_free(s);
      return 0;
    }
    s->readiness = RCLEM_BY_TIMERFD;
  } else {
    s->readiness = RCLEM_BY_WAIT_SET;
    ws_join(s->ctx, s);
  }
  return handle_of(s);
}

static rcl_ret_t event_init(rclem_slot *s) {
  rclem_slot *p = s->parent;
  switch (s->event_kind) {
    case RCLEM_EV_OFFERED_DEADLINE:
      return rcl_publisher_event_init(&s->rcl.event, &p->rcl.publisher,
                                      RCL_PUBLISHER_OFFERED_DEADLINE_MISSED);
    case RCLEM_EV_LIVELINESS_LOST:
      return rcl_publisher_event_init(&s->rcl.event, &p->rcl.publisher,
                                      RCL_PUBLISHER_LIVELINESS_LOST);
    case RCLEM_EV_OFFERED_INCOMPATIBLE:
      return rcl_publisher_event_init(&s->rcl.event, &p->rcl.publisher,
                                      RCL_PUBLISHER_OFFERED_INCOMPATIBLE_QOS);
    case RCLEM_EV_REQUESTED_DEADLINE:
      return rcl_subscription_event_init(&s->rcl.event, &p->rcl.subscription,
                                         RCL_SUBSCRIPTION_REQUESTED_DEADLINE_MISSED);
    case RCLEM_EV_LIVELINESS_CHANGED:
      return rcl_subscription_event_init(&s->rcl.event, &p->rcl.subscription,
                                         RCL_SUBSCRIPTION_LIVELINESS_CHANGED);
    case RCLEM_EV_REQUESTED_INCOMPATIBLE:
      return rcl_subscription_event_init(&s->rcl.event, &p->rcl.subscription,
                                         RCL_SUBSCRIPTION_REQUESTED_INCOMPATIBLE_QOS);
    default:
      return rcl_subscription_event_init(&s->rcl.event, &p->rcl.subscription,
                                         RCL_SUBSCRIPTION_MESSAGE_LOST);
  }
}

/* A watcher of one QoS event kind on a publisher or subscription. It belongs to the parent's node,
 * and closes with the parent (rclem_slot_close). */
int64_t rclem_event_open(int64_t parent_h, int32_t kind) {
  rclem_slot *p = lookup(parent_h);
  if (kind < 0 || kind >= RCLEM_EV_KINDS) return fail_msg("unknown QoS event kind %d", kind), 0;
  int want = offered_kind(kind) ? RCLEM_PUBLISHER : RCLEM_SUBSCRIPTION;
  if (!p) return fail_msg("stale entity handle"), 0;
  if (atomic_load(&p->kind) != want)
    return fail_msg("this QoS event is reported by a %s",
                    offered_kind(kind) ? "publisher" : "subscription"),
           0;
  if (atomic_load(&p->ctx->shutdown)) return set_status(RCLEM_SHUTDOWN), 0;
  rclem_slot *kept = lookup(p->events[kind]);
  if (kept && !kept->event_kept)
    return fail_msg("this QoS event of the entity is already watched (one watcher per kind)"), 0;
  if (kept) {
    kept->event_kept = false;
    atomic_store(&kept->wake.cancelled, 0);
    atomic_store(&kept->wake.pending, 1); /* take what the stash holds */
    atomic_store(&kept->closed, 0);
    return p->events[kind];
  }
  rclem_slot *s = slot_alloc(p->ctx, RCLEM_EVENT);
  if (!s) return fail_msg("out of slots"), 0;
  s->node = p->node;
  s->parent = p;
  s->event_kind = kind;
  s->rcl.event = rcl_get_zero_initialized_event();
  rcl_ret_t r = event_init(s);
  if (r != RCL_RET_OK) {
    if (r == RCL_RET_UNSUPPORTED) {
      rcutils_reset_error();
      fail_msg("this RMW does not report QoS event kind %d", kind);
    } else {
      fail_rcl("rcl event init");
    }
    slot_free(s);
    return 0;
  }
  if (attach_readiness(s, set_evt_cb, &s->rcl.event) != RCLEM_OK) {
    ignore(rcl_event_fini(&s->rcl.event));
    slot_free(s);
    return 0;
  }
  p->events[kind] = handle_of(s);
  return handle_of(s);
}

int64_t rclem_guard_open(int64_t node_h) {
  rclem_slot *s = entity_slot(node_h, RCLEM_GUARD);
  return s ? handle_of(s) : 0;
}

/* The release of an entity handler. */
void rclem_slot_close(int64_t h) { close_slot(h, false); }

/* final: the parent or the node is closing. An event in the wait set outlives its watcher until
 * then (see "qos event" in rcl_shim.h). */
static void close_slot(int64_t h, bool final) {
  rclem_slot *s = lookup(h);
  if (!s) return;
  rcl_node_t *node = s->node ? &s->node->rcl.node : NULL;
  int kind = atomic_load(&s->kind);
  if (kind == RCLEM_EVENT && !final && s->readiness == RCLEM_BY_WAIT_SET) {
    shutdown_slot(s);
    s->event_kept = true;
    return;
  }
  if (kind == RCLEM_PUBLISHER || kind == RCLEM_SUBSCRIPTION)
    for (int k = 0; k < RCLEM_EV_KINDS; k++) close_slot(s->events[k], true); /* stale: no-op */
  /* 1. No new wake-ups: clear the rmw callback. */
  if (s->readiness == RCLEM_BY_RMW) {
    if (kind == RCLEM_SUBSCRIPTION) ignore(set_sub_cb(&s->rcl.subscription, NULL, NULL));
    if (kind == RCLEM_SERVICE) ignore(set_srv_cb(&s->rcl.service, NULL, NULL));
    if (kind == RCLEM_CLIENT) ignore(set_cli_cb(&s->rcl.client, NULL, NULL));
    if (kind == RCLEM_EVENT) ignore(set_evt_cb(&s->rcl.event, NULL, NULL));
  }
  if (s->readiness == RCLEM_BY_WAIT_SET) ws_leave(s->ctx, s);
  /* 2. Nobody can be waiting (the with that owned the entity has ended), but resolve defensively.
   *    shutdown_slot sets closed; then wait out a callback that counted itself before it saw that. */
  shutdown_slot(s);
  while (atomic_load(&s->cb_busy) > 0) sched_yield();
  /* 3. Finalize. */
  switch (kind) {
    case RCLEM_PUBLISHER: ignore(rcl_publisher_fini(&s->rcl.publisher, node)); break;
    case RCLEM_SUBSCRIPTION: ignore(rcl_subscription_fini(&s->rcl.subscription, node)); break;
    case RCLEM_SERVICE: ignore(rcl_service_fini(&s->rcl.service, node)); break;
    case RCLEM_CLIENT: {
      ignore(rcl_client_fini(&s->rcl.client, node));
      pthread_mutex_lock(&s->calls_lock);
      for (rclem_call *c = s->calls, *next; c; c = next) {
        next = c->next;
        free(c->response);
        free(c);
      }
      s->calls = NULL;
      pthread_mutex_unlock(&s->calls_lock);
      break;
    }
    case RCLEM_TIMER:
      ignore(rcl_timer_fini(&s->rcl.timer));
      if (s->timer_fd >= 0) close(s->timer_fd);
      s->timer_fd = -1;
      break;
    case RCLEM_EVENT:
      ignore(rcl_event_fini(&s->rcl.event));
      s->parent->events[s->event_kind] = 0; /* the parent is live: it closes its events first */
      break;
    default: break;
  }
  slot_free(s);
}

/* ---- Data plane (runtime thread, never blocks) ---- */

static rclem_slot *live_slot(int64_t h, rclem_kind kind, int32_t *status) {
  rclem_slot *s = lookup(h);
  if (!s || atomic_load(&s->kind) != (int)kind) {
    *status = fail_msg("stale entity handle");
    return NULL;
  }
  if (atomic_load(&s->closed) || atomic_load(&s->ctx->shutdown)) {
    *status = set_status(RCLEM_SHUTDOWN);
    return NULL;
  }
  *status = RCLEM_OK;
  return s;
}

int32_t rclem_slot_publish(int64_t h, const uint8_t *data, size_t len) {
  int32_t st;
  rclem_slot *s = live_slot(h, RCLEM_PUBLISHER, &st);
  if (!s) return st;
  rcl_serialized_message_t msg = rmw_get_zero_initialized_serialized_message();
  msg.buffer = (uint8_t *)data; /* rmw only reads it */
  msg.buffer_length = len;
  msg.buffer_capacity = len;
  msg.allocator = rcl_get_default_allocator();
  if (rcl_publish_serialized_message(&s->rcl.publisher, &msg, NULL) != RCL_RET_OK)
    return fail_rcl("rcl_publish_serialized_message");
  return RCLEM_OK;
}

/* The burst cap (rcl_shim.h, yield): true when this take must report EMPTY so its loop yields. */
static bool burst_spent(rclem_slot *s) {
  if (s->burst < RCLEM_BURST) return false;
  s->burst = 0;
  s->yield = true;
  return true;
}

em_bytes rclem_slot_take(int64_t h, bool capped) {
  int32_t st;
  rclem_slot *s = live_slot(h, RCLEM_SUBSCRIPTION, &st);
  if (!s) return no_bytes(st);
  if (capped && burst_spent(s)) return no_bytes(RCLEM_EMPTY);
  rcl_serialized_message_t msg = rmw_get_zero_initialized_serialized_message();
  rcl_allocator_t alloc = rcl_get_default_allocator(); /* malloc: the runtime frees with free */
  if (rmw_serialized_message_init(&msg, 0, &alloc) != RMW_RET_OK)
    return fail_rcl("rmw_serialized_message_init"), no_bytes(RCLEM_ERROR);
  rmw_message_info_t info = rmw_get_zero_initialized_message_info();
  rcl_ret_t r = rcl_take_serialized_message(&s->rcl.subscription, &msg, &info, NULL);
  if (r == RCL_RET_SUBSCRIPTION_TAKE_FAILED || (r == RCL_RET_OK && msg.buffer_length == 0)) {
    ignore(rmw_serialized_message_fini(&msg));
    s->burst = 0;
    return no_bytes(RCLEM_EMPTY);
  }
  if (r != RCL_RET_OK) {
    fail_rcl("rcl_take_serialized_message");
    ignore(rmw_serialized_message_fini(&msg));
    return no_bytes(RCLEM_ERROR);
  }
  if (capped) s->burst++;
  s->taken_at = info.received_timestamp;
  return (em_bytes){msg.buffer, msg.buffer_length}; /* ownership passes to the runtime */
}

/* A request header travels as [gid bytes][sequence, 8 bytes little endian]. */
#define RCLEM_HEADER_LEN (RMW_GID_STORAGE_SIZE + 8)

/* Always capped: its only caller is the suspending `receive`. */
em_bytes rclem_slot_take_request(int64_t h) {
  int32_t st;
  rclem_slot *s = live_slot(h, RCLEM_SERVICE, &st);
  if (!s) return no_bytes(st);
  if (burst_spent(s)) return no_bytes(RCLEM_EMPTY);
  const rosidl_typesupport_introspection_c__MessageMembers *m = s->srv_types.request_members;
  void *req = calloc(1, m->size_of_);
  if (!req) return no_bytes(fail_msg("out of memory"));
  m->init_function(req, ROSIDL_RUNTIME_C_MSG_INIT_ALL);
  rmw_request_id_t header;
  rcl_ret_t r = rcl_take_request(&s->rcl.service, &header, req);
  if (r == RCL_RET_SERVICE_TAKE_FAILED) {
    m->fini_function(req);
    free(req);
    s->burst = 0;
    return no_bytes(RCLEM_EMPTY);
  }
  if (r != RCL_RET_OK) {
    fail_rcl("rcl_take_request");
    m->fini_function(req);
    free(req);
    return no_bytes(RCLEM_ERROR);
  }
  /* The one extra copy of the service path: typed request -> CDR (no serialized rcl API). */
  rcl_serialized_message_t cdr = rmw_get_zero_initialized_serialized_message();
  rcl_allocator_t alloc = rcl_get_default_allocator();
  ignore(rmw_serialized_message_init(&cdr, 0, &alloc));
  rmw_ret_t sr = rmw_serialize(req, s->srv_types.request, &cdr);
  m->fini_function(req);
  free(req);
  if (sr != RMW_RET_OK) {
    ignore(rmw_serialized_message_fini(&cdr));
    return no_bytes(fail_rcl("rmw_serialize"));
  }
  size_t len = 1 + RCLEM_HEADER_LEN + cdr.buffer_length;
  uint8_t *out = malloc(len);
  out[0] = RCLEM_HEADER_LEN;
  memcpy(out + 1, header.writer_guid, RMW_GID_STORAGE_SIZE);
  for (int i = 0; i < 8; i++)
    out[1 + RMW_GID_STORAGE_SIZE + i] = (uint8_t)((uint64_t)header.sequence_number >> (8 * i));
  memcpy(out + 1 + RCLEM_HEADER_LEN, cdr.buffer, cdr.buffer_length);
  ignore(rmw_serialized_message_fini(&cdr));
  s->burst++;
  return (em_bytes){out, len};
}

int32_t rclem_slot_send_response(int64_t h, const uint8_t *hdr, size_t hdr_len,
                                 const uint8_t *data, size_t len) {
  int32_t st;
  rclem_slot *s = live_slot(h, RCLEM_SERVICE, &st);
  if (!s) return st;
  if (hdr_len != RCLEM_HEADER_LEN) return fail_msg("malformed request header");
  rmw_request_id_t header;
  memcpy(header.writer_guid, hdr, RMW_GID_STORAGE_SIZE);
  uint64_t seq = 0;
  for (int i = 0; i < 8; i++) seq |= (uint64_t)hdr[RMW_GID_STORAGE_SIZE + i] << (8 * i);
  header.sequence_number = (int64_t)seq;
  const rosidl_typesupport_introspection_c__MessageMembers *m = s->srv_types.response_members;
  void *resp = calloc(1, m->size_of_);
  if (!resp) return fail_msg("out of memory");
  m->init_function(resp, ROSIDL_RUNTIME_C_MSG_INIT_ALL);
  rcl_serialized_message_t cdr = rmw_get_zero_initialized_serialized_message();
  cdr.buffer = (uint8_t *)data;
  cdr.buffer_length = cdr.buffer_capacity = len;
  cdr.allocator = rcl_get_default_allocator();
  int32_t status = RCLEM_OK;
  if (rmw_deserialize(&cdr, s->srv_types.response, resp) != RMW_RET_OK)
    status = fail_rcl("rmw_deserialize");
  else {
    rcl_ret_t r = rcl_send_response(&s->rcl.service, &header, resp);
    // TIMEOUT: no response reader matches the request's writer, as when the client exited mid-call.
    // rclcpp drops the response the same way.
    if (r == RCL_RET_TIMEOUT)
      rcutils_reset_error();
    else if (r != RCL_RET_OK)
      status = fail_rcl("rcl_send_response");
  }
  m->fini_function(resp);
  free(resp);
  return status;
}

static void unlink_call(rclem_slot *s, rclem_call *c);
static void sweep_calls(rclem_slot *s);

int64_t rclem_slot_send_request(int64_t h, const uint8_t *data, size_t len) {
  int32_t st;
  rclem_slot *s = live_slot(h, RCLEM_CLIENT, &st);
  if (!s) return -1;
  const rosidl_typesupport_introspection_c__MessageMembers *m = s->srv_types.request_members;
  void *req = calloc(1, m->size_of_);
  if (!req) return fail_msg("out of memory"), -1;
  m->init_function(req, ROSIDL_RUNTIME_C_MSG_INIT_ALL);
  rcl_serialized_message_t cdr = rmw_get_zero_initialized_serialized_message();
  cdr.buffer = (uint8_t *)data;
  cdr.buffer_length = cdr.buffer_capacity = len;
  cdr.allocator = rcl_get_default_allocator();
  int64_t seq = -1;
  if (rmw_deserialize(&cdr, s->srv_types.request, req) != RMW_RET_OK) {
    fail_rcl("rmw_deserialize");
  } else {
    /* The call entry exists before the request leaves, so a response cannot beat it. */
    rclem_call *c = calloc(1, sizeof *c);
    if (!c) {
      m->fini_function(req);
      free(req);
      return fail_msg("out of memory"), -1;
    }
    sweep_calls(s);
    pthread_mutex_lock(&s->calls_lock); /* never held across rcl: insert, unlock, send, fill */
    c->seq = -1;
    c->next = s->calls;
    s->calls = c;
    pthread_mutex_unlock(&s->calls_lock);
    if (rcl_send_request(&s->rcl.client, req, &seq) != RCL_RET_OK) {
      fail_rcl("rcl_send_request");
      seq = -1;
    }
    pthread_mutex_lock(&s->calls_lock);
    c->seq = seq;
    if (seq < 0) unlink_call(s, c); /* the request never left: nobody will wait for it */
    pthread_mutex_unlock(&s->calls_lock);
    if (seq < 0) free(c);
  }
  m->fini_function(req);
  free(req);
  return seq;
}

/* calls_lock held. */
static void unlink_call(rclem_slot *s, rclem_call *c) {
  for (rclem_call **p = &s->calls; *p; p = &(*p)->next) {
    if (*p == c) {
      *p = c->next;
      return;
    }
  }
}

/* Runtime thread: free the calls whose tasks were cancelled (Task.timeout, group end), whether or
 * not their responses arrived; a response that comes later matches no call and is dropped. */
static void sweep_calls(rclem_slot *s) {
  pthread_mutex_lock(&s->calls_lock);
  for (rclem_call **p = &s->calls; *p;) {
    rclem_call *c = *p;
    if (atomic_load(&c->waiter.cancelled)) {
      *p = c->next;
      free(c->response);
      free(c);
    } else {
      p = &c->next;
    }
  }
  pthread_mutex_unlock(&s->calls_lock);
}

/* Runtime thread: take every response that has arrived, file it under its call, and wake the
 * calls whose responses arrived. rcl is called without calls_lock. RCLEM_ERROR if a take failed. */
static int32_t drain_responses(rclem_slot *s) {
  const rosidl_typesupport_introspection_c__MessageMembers *m = s->srv_types.response_members;
  sweep_calls(s);
  for (;;) {
    void *resp = calloc(1, m->size_of_);
    if (!resp) return fail_msg("out of memory");
    m->init_function(resp, ROSIDL_RUNTIME_C_MSG_INIT_ALL);
    rmw_request_id_t header;
    rcl_ret_t r = rcl_take_response(&s->rcl.client, &header, resp);
    if (r != RCL_RET_OK) {
      int32_t status = r == RCL_RET_CLIENT_TAKE_FAILED ? RCLEM_OK : fail_rcl("rcl_take_response");
      m->fini_function(resp);
      free(resp);
      return status;
    }
    rcl_serialized_message_t cdr = rmw_get_zero_initialized_serialized_message();
    rcl_allocator_t alloc = rcl_get_default_allocator();
    ignore(rmw_serialized_message_init(&cdr, 0, &alloc));
    bool ok = rmw_serialize(resp, s->srv_types.response, &cdr) == RMW_RET_OK;
    m->fini_function(resp);
    free(resp);
    pthread_mutex_lock(&s->calls_lock);
    rclem_call **p = &s->calls;
    for (; *p; p = &(*p)->next)
      if ((*p)->seq == header.sequence_number) break;
    rclem_call *c = *p;
    if (c && atomic_load(&c->waiter.cancelled)) {
      *p = c->next; /* nobody waits any more: drop it */
      free(c);
      c = NULL;
    }
    if (c) {
      c->arrived = true;
      c->failed = !ok; /* its take reports the error */
      if (ok) {
        c->response = cdr.buffer;
        c->response_len = cdr.buffer_length;
        cdr.buffer = NULL;
      }
      claim_and_complete(&c->waiter, RCLEM_OK);
    }
    pthread_mutex_unlock(&s->calls_lock);
    if (cdr.buffer) ignore(rmw_serialized_message_fini(&cdr));
  }
}

em_bytes rclem_slot_take_response(int64_t h, int64_t seq) {
  int32_t st;
  rclem_slot *s = live_slot(h, RCLEM_CLIENT, &st);
  if (!s) return no_bytes(st);
  if (atomic_exchange(&s->wake.pending, 0) && drain_responses(s) != RCLEM_OK)
    return no_bytes(RCLEM_ERROR);
  em_bytes out = {NULL, 0};
  bool failed = false, others_parked = false;
  pthread_mutex_lock(&s->calls_lock);
  for (rclem_call **p = &s->calls; *p;) {
    rclem_call *c = *p;
    if (c->seq == seq && c->arrived) {
      out = (em_bytes){c->response, c->response_len};
      failed = c->failed;
      *p = c->next;
      free(c);
      continue;
    }
    if (atomic_load(&c->waiter.task)) others_parked = true;
    p = &c->next;
  }
  pthread_mutex_unlock(&s->calls_lock);
  /* The wait thread stops watching a ready client. Calls still parked when this one leaves need
   * the client watched again, or their responses sit unread. */
  if (others_parked && s->readiness == RCLEM_BY_WAIT_SET) arm_wait_set(s, NULL);
  if (failed) return no_bytes(fail_msg("rmw_serialize: could not serialize the response"));
  if (!out.data) set_status(RCLEM_EMPTY);
  return out;
}

int32_t rclem_slot_timer_fire(int64_t h) {
  int32_t st;
  rclem_slot *s = live_slot(h, RCLEM_TIMER, &st);
  if (!s) return st;
  bool ready = false;
  if (rcl_timer_is_ready(&s->rcl.timer, &ready) != RCL_RET_OK) return fail_rcl("rcl_timer_is_ready");
  if (!ready) return set_status(RCLEM_EMPTY);
  rcl_ret_t r = rcl_timer_call_with_info(&s->rcl.timer, &s->timer_info);
  if (r == RCL_RET_TIMER_CANCELED) return set_status(RCLEM_EMPTY);
  if (r != RCL_RET_OK) return fail_rcl("rcl_timer_call_with_info");
  return RCLEM_FIRED;
}

int64_t rclem_slot_timer_expected(int64_t h) {
  rclem_slot *s = lookup(h);
  return s ? s->timer_info.expected_call_time : 0;
}

int64_t rclem_slot_timer_actual(int64_t h) {
  rclem_slot *s = lookup(h);
  return s ? s->timer_info.actual_call_time : 0;
}

static void timer_fd_arm(rclem_slot *s);

/* A task parked on an Events timer stays registered on the fd, which follows the new deadline. */
void rclem_slot_timer_cancel(int64_t h) {
  rclem_slot *s = lookup(h);
  if (!s || atomic_load(&s->kind) != RCLEM_TIMER) return;
  ignore(rcl_timer_cancel(&s->rcl.timer));
  if (s->timer_fd >= 0) timer_fd_arm(s);
}

/* Restarts the period (and undoes cancel). */
void rclem_slot_timer_reset(int64_t h) {
  rclem_slot *s = lookup(h);
  if (!s || atomic_load(&s->kind) != RCLEM_TIMER) return;
  ignore(rcl_timer_reset(&s->rcl.timer));
  if (s->timer_fd >= 0) timer_fd_arm(s);
}

int32_t rclem_slot_trigger(int64_t h) {
  int32_t st;
  rclem_slot *s = live_slot(h, RCLEM_GUARD, &st);
  if (!s) return st;
  atomic_store(&s->triggered, 1);
  rclem_notify(&s->wake);
  return RCLEM_OK;
}

int32_t rclem_slot_take_trigger(int64_t h) {
  int32_t st;
  rclem_slot *s = live_slot(h, RCLEM_GUARD, &st);
  if (!s) return st;
  return atomic_exchange(&s->triggered, 0) ? RCLEM_FIRED : set_status(RCLEM_EMPTY);
}

bool rclem_slot_server_ready(int64_t h) {
  rclem_slot *s = lookup(h);
  if (!s || atomic_load(&s->kind) != RCLEM_CLIENT) return false;
  bool available = false;
  if (rcl_service_server_is_available(&s->node->rcl.node, &s->rcl.client, &available) != RCL_RET_OK)
    rcutils_reset_error();
  return available;
}

/* The matched peer count of a subscription (its publishers) or a publisher (its subscriptions);
 * -1 with the status set otherwise. Runtime thread, never blocks. */
int32_t rclem_slot_matched(int64_t h) {
  int32_t st;
  int kind = RCLEM_FREE;
  rclem_slot *s = lookup(h);
  if (s) kind = atomic_load(&s->kind);
  if (kind != RCLEM_SUBSCRIPTION && kind != RCLEM_PUBLISHER)
    return fail_msg("stale publisher or subscription handle"), -1;
  if (!live_slot(h, (rclem_kind)kind, &st)) return -1;
  size_t n = 0;
  rcl_ret_t r = kind == RCLEM_SUBSCRIPTION
                  ? rcl_subscription_get_publisher_count(&s->rcl.subscription, &n)
                  : rcl_publisher_get_subscription_count(&s->rcl.publisher, &n);
  if (r != RCL_RET_OK) return fail_rcl("matched count"), -1;
  return (int32_t)n;
}

/* Whether the middleware applies the subscription's content filter. */
bool rclem_slot_filtered(int64_t h) {
  rclem_slot *s = lookup(h);
  return s && atomic_load(&s->kind) == RCLEM_SUBSCRIPTION &&
         rcl_subscription_is_cft_enabled(&s->rcl.subscription);
}

/* When the message that the last take returned arrived (rmw's received_timestamp, ns since the
 * Unix epoch); 0 if unknown. */
int64_t rclem_slot_taken_at(int64_t h) {
  rclem_slot *s = lookup(h);
  return s && atomic_load(&s->kind) == RCLEM_SUBSCRIPTION ? s->taken_at : 0;
}

/* One rcl_take_event: the current totals of the slot's kind into t (total; alive and not alive for
 * liveliness changed; total and the last policy for incompatible QoS). */
static rcl_ret_t take_totals(rclem_slot *s, int64_t t[2]) {
  union {
    rmw_offered_deadline_missed_status_t offered_deadline;
    rmw_requested_deadline_missed_status_t requested_deadline;
    rmw_liveliness_lost_status_t lost;
    rmw_liveliness_changed_status_t changed;
    rmw_qos_incompatible_event_status_t incompatible;
    rmw_message_lost_status_t message_lost;
  } u;
  memset(&u, 0, sizeof u);
  rcl_ret_t r = rcl_take_event(&s->rcl.event, &u);
  if (r != RCL_RET_OK) return r;
  t[1] = 0;
  switch (s->event_kind) {
    case RCLEM_EV_OFFERED_DEADLINE: t[0] = u.offered_deadline.total_count; break;
    case RCLEM_EV_REQUESTED_DEADLINE: t[0] = u.requested_deadline.total_count; break;
    case RCLEM_EV_LIVELINESS_LOST: t[0] = u.lost.total_count; break;
    case RCLEM_EV_LIVELINESS_CHANGED:
      t[0] = u.changed.alive_count;
      t[1] = u.changed.not_alive_count;
      break;
    case RCLEM_EV_OFFERED_INCOMPATIBLE:
    case RCLEM_EV_REQUESTED_INCOMPATIBLE:
      t[0] = u.incompatible.total_count;
      t[1] = u.incompatible.last_policy_kind;
      break;
    default: t[0] = (int64_t)u.message_lost.total_count; break;
  }
  return RCL_RET_OK;
}

/* RCLEM_TAKEN with the status in event_fields, EMPTY when the totals are those the parent last
 * reported for this kind. */
int32_t rclem_slot_take_event(int64_t h) {
  int32_t st;
  rclem_slot *s = live_slot(h, RCLEM_EVENT, &st);
  if (!s) return st;
  int64_t t[2];
  if (s->readiness == RCLEM_BY_WAIT_SET) {
    pthread_mutex_lock(&s->calls_lock);
    bool stashed = s->event_stashed;
    memcpy(t, s->event_stash, sizeof t);
    pthread_mutex_unlock(&s->calls_lock);
    if (!stashed) return set_status(RCLEM_EMPTY);
  } else {
    rcl_ret_t r = take_totals(s, t);
    if (r == RCL_RET_EVENT_TAKE_FAILED) {
      rcutils_reset_error();
      return set_status(RCLEM_EMPTY);
    }
    if (r != RCL_RET_OK) return fail_rcl("rcl_take_event");
  }
  int64_t *seen = s->parent->events_seen[s->event_kind];
  int64_t *f = s->event_fields;
  bool changed;
  if (s->event_kind == RCLEM_EV_LIVELINESS_CHANGED) {
    f[0] = t[0];
    f[1] = t[1];
    f[2] = t[0] - seen[0];
    f[3] = t[1] - seen[1];
    changed = f[2] != 0 || f[3] != 0;
  } else {
    f[0] = t[0];
    f[1] = t[0] - seen[0];
    f[2] = t[1];
    changed = f[1] > 0;
  }
  if (!changed) return set_status(RCLEM_EMPTY);
  seen[0] = t[0];
  seen[1] = t[1];
  return set_status(RCLEM_TAKEN);
}

int32_t rclem_slot_event_kind(int64_t h) {
  rclem_slot *s = lookup(h);
  return s && atomic_load(&s->kind) == RCLEM_EVENT ? s->event_kind : -1;
}

/* Field `index` of the last TAKEN status (layout by kind in rcl.emel, qos_status). */
int64_t rclem_slot_event_field(int64_t h, int32_t index) {
  rclem_slot *s = lookup(h);
  if (!s || atomic_load(&s->kind) != RCLEM_EVENT || index < 0 || index >= 5) return 0;
  return s->event_fields[index];
}

int32_t rclem_slot_assert_liveliness(int64_t h) {
  int32_t st;
  rclem_slot *s = live_slot(h, RCLEM_PUBLISHER, &st);
  if (!s) return st;
  if (rcl_publisher_assert_liveliness(&s->rcl.publisher) != RCL_RET_OK)
    return fail_rcl("rcl_publisher_assert_liveliness");
  return RCLEM_OK;
}

/* ---- Parking (runtime thread) ---- */

/* Arms the timerfd at the timer's next call, or disarms it while the timer is cancelled. On any
 * other failure it fires at once, so the waiter wakes and rclem_slot_timer_fire reports the error. */
static void timer_fd_arm(rclem_slot *s) {
  int64_t ns = 1;
  struct itimerspec its;
  memset(&its, 0, sizeof its);
  rcl_ret_t r = rcl_timer_get_time_until_next_call(&s->rcl.timer, &ns);
  if (r != RCL_RET_OK) rcutils_reset_error();
  if (r != RCL_RET_TIMER_CANCELED) {
    if (r != RCL_RET_OK || ns < 1) ns = 1; /* 0 would disarm it: due now means in 1 ns */
    its.it_value.tv_sec = ns / 1000000000;
    its.it_value.tv_nsec = ns % 1000000000;
  }
  (void)timerfd_settime(s->timer_fd, 0, &its, NULL); /* fails only for a bad fd or value */
}

static void timer_ready_cb(em_task *task, void *ctx) {
  rclem_slot *s = ctx;
  uint64_t expirations;
  ssize_t n = read(s->timer_fd, &expirations, sizeof expirations); /* drains it */
  (void)n;
  bool ready = false;
  if (rcl_timer_is_ready(&s->rcl.timer, &ready) == RCL_RET_OK && !ready) {
    timer_fd_arm(s); /* a reset moved the deadline */
    em_on_readable(s->timer_fd, task, timer_ready_cb, s);
    return;
  }
  rcutils_reset_error();
  em_task *expected = task;
  if (atomic_compare_exchange_strong(&s->wake.task, &expected, NULL)) em_complete_int(task, RCLEM_OK);
}

static void arm_timer(rclem_slot *s, em_task *task) {
  timer_fd_arm(s);
  em_on_readable(s->timer_fd, task, timer_ready_cb, s);
}

static void yield_cb(em_task *task, void *ctx) {
  (void)ctx;
  em_complete_int(task, RCLEM_OK);
}

void rclem_slot_park(int64_t h, int64_t key, em_task *task) {
  rclem_slot *s = lookup(h);
  if (!s) {
    /* Stale: the entity was closed, by another task, between the waiter's take and this park. That
     * is the same as a close during the wait, which completes with SHUTDOWN (shutdown_slot). */
    em_complete_int(task, RCLEM_SHUTDOWN);
    return;
  }
  if (s->readiness == RCLEM_BY_WAIT_SET && atomic_load(&s->ctx->ws_failed)) {
    em_complete_int(task, fail_msg("%s", s->ctx->ws_error));
    return;
  }
  int kind = atomic_load(&s->kind);
  if (kind == RCLEM_CLIENT) {
    /* Park on the call's own waiter. pending on the slot means "someone must drain". */
    pthread_mutex_lock(&s->calls_lock);
    rclem_call *c = s->calls;
    while (c && c->seq != key) c = c->next;
    bool now = !c || c->arrived || atomic_load(&s->wake.pending);
    pthread_mutex_unlock(&s->calls_lock);
    if (now) {
      em_complete_int(task, atomic_load(&s->closed) ? RCLEM_SHUTDOWN : RCLEM_OK);
      return;
    }
    /* `c` stays allocated while its waiter can be armed: only take_response (by this task, after
     * completion), sweep_calls (after cancel) or close (after shutdown_slot) free it. */
    park_on(&c->waiter, &s->closed, task, s, NULL,
            s->readiness == RCLEM_BY_WAIT_SET ? arm_wait_set : NULL);
    if (atomic_load(&s->wake.pending)) claim_and_complete(&c->waiter, RCLEM_OK);
    /* A cancelled call (Task.timeout, group end) has waiter.cancelled set by cancel_cb; the next
     * send or drain frees it, and drops its response if it ever comes. */
    return;
  }
  if (s->yield) {
    s->yield = false;
    em_after(0, task, yield_cb, NULL);
    return;
  }
  rclem_arm_fn before = NULL, after = NULL;
  if (s->readiness == RCLEM_BY_TIMERFD) before = arm_timer;
  if (s->readiness == RCLEM_BY_WAIT_SET) after = arm_wait_set;
  park_on(&s->wake, &s->closed, task, s, before, after);
}

static void server_poll_cb(em_task *task, void *ctx) {
  rclem_slot *s = ctx;
  if (!rclem_slot_server_ready(handle_of(s))) {
    em_after(RCLEM_SERVER_POLL_MS, task, server_poll_cb, s);
    return;
  }
  em_task *expected = task;
  if (atomic_compare_exchange_strong(&s->server_wake.task, &expected, NULL))
    em_complete_int(task, RCLEM_OK);
}

static void arm_server_poll(rclem_slot *s, em_task *task) {
  em_after(0, task, server_poll_cb, s);
}

void rclem_slot_park_server(int64_t h, em_task *task) {
  rclem_slot *s = lookup(h);
  if (!s) {
    em_complete_int(task, RCLEM_SHUTDOWN); /* closed, as in rclem_slot_park */
    return;
  }
  if (atomic_load(&s->kind) != RCLEM_CLIENT) {
    em_complete_int(task, fail_msg("not a client handle"));
    return;
  }
  park_on(&s->server_wake, &s->closed, task, s, arm_server_poll, NULL);
}
