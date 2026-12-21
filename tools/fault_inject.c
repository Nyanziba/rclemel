/* LD_PRELOAD fault injection for faults.sh: makes one rcl or libc call fail so that the shim's
 * error paths run against the real rcl.
 *   FAULT=rcl_wait:N   every rcl_wait after the first N fails with "injected rcl_wait failure"
 *   FAULT=signal_pipe  the first pipe() after rcl_init and rcl_clock_init fails with EMFILE (the
 *                      signal relay's pipe, the last step of rclem_context_start)
 *   FAULT=unsupported  the on-new-data setters of subscriptions, services and clients return
 *                      RCL_RET_UNSUPPORTED, as from an RMW without them; logged as "fault: unsupported
 *                      <setter>", and the first rcl_wait after it as "fault: rcl_wait"
 * Calls that release what rclem_context_start acquires are logged to stderr as "fault: <name>". */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <rcl/rcl.h>
#include <rcutils/error_handling.h>

#define REAL(name)                                    \
  static __typeof__(name) *real_##name;               \
  if (!real_##name) real_##name = (__typeof__(name) *)dlsym(RTLD_NEXT, #name)

static const char *fault(void) {
  const char *f = getenv("FAULT");
  return f ? f : "";
}

static atomic_int refused;

rcl_ret_t rcl_wait(rcl_wait_set_t *ws, int64_t timeout) {
  static atomic_int calls, logged;
  REAL(rcl_wait);
  if (atomic_load(&refused) && !atomic_exchange(&logged, 1)) fprintf(stderr, "fault: rcl_wait\n");
  if (strncmp(fault(), "rcl_wait:", 9) == 0 && atomic_fetch_add(&calls, 1) >= atoi(fault() + 9)) {
    RCUTILS_SET_ERROR_MSG("injected rcl_wait failure");
    return RCL_RET_ERROR;
  }
  return real_rcl_wait(ws, timeout);
}

static atomic_int initialized, clock_ready;

rcl_ret_t rcl_init(int argc, char const *const *argv, const rcl_init_options_t *options,
                   rcl_context_t *context) {
  REAL(rcl_init);
  rcl_ret_t r = real_rcl_init(argc, argv, options, context);
  atomic_store(&initialized, 1);
  return r;
}

rcl_ret_t rcl_clock_init(rcl_clock_type_t type, rcl_clock_t *clock, rcl_allocator_t *allocator) {
  REAL(rcl_clock_init);
  rcl_ret_t r = real_rcl_clock_init(type, clock, allocator);
  if (atomic_load(&initialized)) atomic_store(&clock_ready, 1);
  return r;
}

int pipe(int fds[2]) {
  REAL(pipe);
  if (strcmp(fault(), "signal_pipe") == 0 && atomic_exchange(&clock_ready, 0)) {
    errno = EMFILE;
    return -1;
  }
  return real_pipe(fds);
}

#define LOGGED(name, param)                    \
  rcl_ret_t name(param *p) {                   \
    REAL(name);                                \
    fprintf(stderr, "fault: %s\n", #name);     \
    return real_##name(p);                     \
  }

LOGGED(rcl_wait_set_fini, rcl_wait_set_t)
LOGGED(rcl_guard_condition_fini, rcl_guard_condition_t)
LOGGED(rcl_clock_fini, rcl_clock_t)
LOGGED(rcl_shutdown, rcl_context_t)
LOGGED(rcl_context_fini, rcl_context_t)
LOGGED(rcl_init_options_fini, rcl_init_options_t)

#define REFUSED(name, entity)                                                          \
  rcl_ret_t name(const entity *e, rcl_event_callback_t cb, const void *user) {         \
    REAL(name);                                                                        \
    if (strcmp(fault(), "unsupported") != 0 || !cb) return real_##name(e, cb, user);   \
    atomic_store(&refused, 1);                                                         \
    fprintf(stderr, "fault: unsupported %s\n", #name);                                 \
    RCUTILS_SET_ERROR_MSG("injected: no on-new-data callbacks in this RMW");           \
    return RCL_RET_UNSUPPORTED;                                                        \
  }

REFUSED(rcl_subscription_set_on_new_message_callback, rcl_subscription_t)
REFUSED(rcl_service_set_on_new_request_callback, rcl_service_t)
REFUSED(rcl_client_set_on_new_response_callback, rcl_client_t)
