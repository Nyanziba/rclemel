/* LD_PRELOAD fault injection for faults.sh: makes one rcl or libc call fail so that the shim's
 * error paths run against the real rcl.
 *   FAULT=rcl_wait:N   every rcl_wait after the first N fails with "injected rcl_wait failure"
 *   FAULT=signal_pipe  the first pipe() after rcl_init and rcl_clock_init fails with EMFILE (the
 *                      signal relay's pipe, the last step of rclem_context_start)
 * Calls that release what rclem_context_start acquires, and every rcl_publish_serialized_message
 * (intra.sh counts what reaches the middleware), are logged to stderr as "fault: <name>". */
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

rcl_ret_t rcl_wait(rcl_wait_set_t *ws, int64_t timeout) {
  static atomic_int calls;
  REAL(rcl_wait);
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

rcl_ret_t rcl_publish_serialized_message(const rcl_publisher_t *publisher,
                                         const rcl_serialized_message_t *message,
                                         rmw_publisher_allocation_t *allocation) {
  REAL(rcl_publish_serialized_message);
  fprintf(stderr, "fault: rcl_publish_serialized_message\n");
  return real_rcl_publish_serialized_message(publisher, message, allocation);
}
