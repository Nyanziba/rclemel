#define _GNU_SOURCE
/* rclemel: OS processes for the supervisor (`@external(c, "./proc.c", ...)` in proc.emel). POSIX
 * and Linux (prctl, close_range), no ROS. The parent may have other threads (DDS), and only the
 * forking thread exists in the child, so the child sticks to calls that are safe there: the POSIX
 * async-signal-safe list, plus prctl and execvp, which are not on that list but are safe after fork
 * in glibc in practice. */

#include <errno.h>
#include <limits.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

int64_t sv_spawn(const char *joined, const char *log_path, const char *header);
int32_t sv_signal(int64_t pid, int32_t sig);
int32_t sv_reap(int64_t pid);
char *sv_tail(const char *path, int32_t max_bytes);
char *sv_strerror(int32_t errnum);
int32_t sv_ignore_stop_signals(void);

static int write_all(int fd, const char *p, size_t n) {
  while (n > 0) {
    ssize_t w = write(fd, p, n);
    if (w < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    p += w;
    n -= (size_t)w;
  }
  return 0;
}

/* An fd of 3 or more, so dup2 onto 0, 1 and 2 in the child never overwrites another one we need. */
static int high_fd(int fd) {
  if (fd < 0 || fd >= 3) return fd;
  int h = fcntl(fd, F_DUPFD_CLOEXEC, 3);
  int saved = errno;
  close(fd);
  errno = saved;
  return h;
}

static void close_from_3(int max_fd) {
#ifdef SYS_close_range
  if (syscall(SYS_close_range, 3U, ~0U, 0U) == 0) return;
#endif
  for (int fd = 3; fd < max_fd; fd++) close(fd);
}

/* strerror is not async-signal-safe, so the child writes the number. */
static void write_errno(int fd, int e) {
  char digits[12];
  size_t i = sizeof digits;
  unsigned v = e < 0 ? 0U : (unsigned)e;
  do {
    digits[--i] = (char)('0' + v % 10);
    v /= 10;
  } while (v > 0 && i > 0);
  write_all(fd, digits + i, sizeof digits - i);
}

static void child(char **argv, int log_fd, int null_fd, pid_t parent, int max_fd) {
  setpgid(0, 0);
  /* The signal comes when the forking thread exits; fork runs on the thread that runs Emela. */
  prctl(PR_SET_PDEATHSIG, SIGTERM);
  if (getppid() != parent) _exit(127);
  struct sigaction dfl;
  memset(&dfl, 0, sizeof dfl);
  dfl.sa_handler = SIG_DFL;
  sigemptyset(&dfl.sa_mask);
  for (int sig = 1; sig < NSIG; sig++) sigaction(sig, &dfl, NULL);
  sigset_t none;
  sigemptyset(&none);
  sigprocmask(SIG_SETMASK, &none, NULL);
  if (dup2(null_fd, 0) < 0 || dup2(log_fd, 1) < 0 || dup2(log_fd, 2) < 0) _exit(127);
  close_from_3(max_fd);
  execvp(argv[0], argv);
  int e = errno;
  write_all(2, "exec ", 5);
  write_all(2, argv[0], strlen(argv[0]));
  write_all(2, ": errno ", 8);
  write_errno(2, e);
  write_all(2, "\n", 1);
  _exit(127);
}

int64_t sv_spawn(const char *joined, const char *log_path, const char *header) {
  size_t n = 1;
  for (const char *p = joined; *p; p++) n += *p == '\n';
  char *buf = strdup(joined);
  char **argv = calloc(n + 1, sizeof *argv);
  if (!buf || !argv) {
    free(buf);
    free(argv);
    return -ENOMEM;
  }
  size_t i = 0;
  for (char *tok = buf, *nl; tok; tok = nl ? nl + 1 : NULL) {
    nl = strchr(tok, '\n');
    if (nl) *nl = '\0';
    argv[i++] = tok;
  }
  argv[i] = NULL;

  int err = 0;
  int null_fd = -1;
  int log_fd = high_fd(open(log_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644));
  if (log_fd < 0) err = errno;
  /* A full disk should not keep the node from starting; the header is only a marker. */
  if (!err && write_all(log_fd, header, strlen(header)) == 0) write_all(log_fd, "\n", 1);
  if (!err) {
    null_fd = high_fd(open("/dev/null", O_RDONLY | O_CLOEXEC));
    if (null_fd < 0) err = errno;
  }
  long open_max = sysconf(_SC_OPEN_MAX);
  int max_fd = open_max > 0 && open_max <= INT_MAX ? (int)open_max : 65536;
  pid_t parent = getpid();
  pid_t pid = -1;
  if (!err) {
    pid = fork();
    if (pid == 0) child(argv, log_fd, null_fd, parent, max_fd);
    if (pid < 0) err = errno;
  }
  if (pid > 0) setpgid(pid, pid);
  if (log_fd >= 0) close(log_fd);
  if (null_fd >= 0) close(null_fd);
  free(argv);
  free(buf);
  return err ? -(int64_t)err : (int64_t)pid;
}

int32_t sv_signal(int64_t pid, int32_t sig) {
  if (pid <= 0) return -EINVAL;
  if (kill(-(pid_t)pid, sig) == 0 || errno == ESRCH) return 0;
  return -errno;
}

int32_t sv_reap(int64_t pid) {
  int st = 0;
  pid_t r = waitpid((pid_t)pid, &st, WNOHANG);
  if (r == 0) return -1;
  if (r < 0) return errno == ECHILD ? -2 : -1;
  kill(-(pid_t)pid, SIGKILL);
  if (WIFEXITED(st)) return WEXITSTATUS(st);
  if (WIFSIGNALED(st)) return 1000 + WTERMSIG(st);
  return -1;
}

char *sv_tail(const char *path, int32_t max_bytes) {
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  struct stat sb;
  if (fd < 0 || max_bytes <= 0 || fstat(fd, &sb) < 0) {
    if (fd >= 0) close(fd);
    return strdup("");
  }
  off_t start = sb.st_size > max_bytes ? sb.st_size - max_bytes : 0;
  size_t want = (size_t)(sb.st_size - start);
  char *buf = malloc(want + 1);
  if (!buf) {
    close(fd);
    return strdup("");
  }
  size_t got = 0;
  while (got < want) {
    ssize_t r = pread(fd, buf + got, want - got, start + (off_t)got);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) break;
    got += (size_t)r;
  }
  close(fd);
  size_t from = 0;
  if (start > 0) {
    char *nl = memchr(buf, '\n', got);
    if (nl) from = (size_t)(nl - buf) + 1;
  }
  size_t out = 0;
  for (size_t k = from; k < got; k++) {
    unsigned char c = (unsigned char)buf[k];
    buf[out++] = (c >= 0x80 || (c < 0x20 && c != '\n' && c != '\t') || c == 0x7f) ? '?' : (char)c;
  }
  buf[out] = '\0';
  return buf;
}

char *sv_strerror(int32_t errnum) { return strdup(strerror(errnum)); }

int32_t sv_ignore_stop_signals(void) {
  struct sigaction ign;
  memset(&ign, 0, sizeof ign);
  ign.sa_handler = SIG_IGN;
  sigemptyset(&ign.sa_mask);
  int r = sigaction(SIGINT, &ign, NULL);
  return sigaction(SIGTERM, &ign, NULL) == 0 && r == 0 ? 0 : -errno;
}
