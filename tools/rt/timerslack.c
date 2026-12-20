/* LD_PRELOAD that sets the timer slack of the main thread before the program starts its threads, so
 * they inherit it (threads that another preloaded library's constructor started keep the default).
 * $RT_TIMERSLACK_NS, default 1 ns; Linux's default is 50 us for threads that are not real-time.
 *   gcc -shared -fPIC -o timerslack.so tools/rt/timerslack.c */
#include <stdlib.h>
#include <sys/prctl.h>

__attribute__((constructor)) static void set_slack(void) {
  const char *s = getenv("RT_TIMERSLACK_NS");
  prctl(PR_SET_TIMERSLACK, s ? strtoul(s, NULL, 10) : 1UL, 0, 0, 0);
}
