// SPDX-License-Identifier: GPL-3.0-or-later

// Which descriptors an exec closes: those marked close-on-exec (fcntl FD_CLOEXEC, ioctl
// FIOCLEX, open O_CLOEXEC), after fork and execve and through posix_spawn, but not a dup of
// one, and not one a spawn's addinherit_np or addopen (even with O_CLOEXEC) names; a dup2
// action onto the same number leaves it close-on-exec. With POSIX_SPAWN_CLOEXEC_DEFAULT
// only what the actions name stays. A program that forks and execs a helper waits for EOF
// on a close-on-exec pipe to learn that the exec happened (Rust's Command, OpenCode's
// sidecar): a pipe kept open hangs it.
#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "abi.h"

extern char** environ;

static char g_self[1024];

// In the new image: one record per descriptor named after the label, "closed" or "open"
// with its close-on-exec flag. Each comes as "fd:dev:ino", the file the parent had there: a
// number the new image's own start-up took again (a logging socket) is not the parent's.
static int report(int argc, char** argv) {
  for (int i = 3; i < argc; ++i) {
    int fd = 0;
    long long dev = 0, ino = 0;
    sscanf(argv[i], "%d:%lld:%lld", &fd, &dev, &ino);
    int fl = fcntl(fd, F_GETFD);
    struct stat st;
    if (fl >= 0 && ino && (fstat(fd, &st) || st.st_dev != dev || (long long)st.st_ino != ino))
      fl = -1;
    char key[96];
    snprintf(key, sizeof key, "%s %d", argv[2], i - 3);
    if (fl < 0) REC(key, "closed");
    else REC(key, "open, close-on-exec %d", (fl & FD_CLOEXEC) ? 1 : 0);
  }
  return 0;
}

static void args_for(char** args, char bufs[][64], const char* label, const int* fds, int n) {
  args[0] = g_self;
  args[1] = "report";
  args[2] = (char*)label;
  for (int i = 0; i < n; ++i) {
    struct stat st;
    if (fstat(fds[i], &st)) memset(&st, 0, sizeof st);  // opened by the spawn: not checked
    snprintf(bufs[i], 64, "%d:%lld:%lld", fds[i], (long long)st.st_dev, (long long)st.st_ino);
    args[3 + i] = bufs[i];
  }
  args[3 + n] = NULL;
}

static void fork_exec(const char* label, const int* fds, int n) {
  char* args[12];
  char bufs[8][64];
  args_for(args, bufs, label, fds, n);
  fflush(stdout);
  pid_t pid = fork();
  if (pid == 0) {
    execv(g_self, args);
    _exit(127);
  }
  int st = 0;
  if (pid < 0 || waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st))
    REC(label, "child failed");
}

static void spawn(const char* label, const int* fds, int n, posix_spawn_file_actions_t* fa,
                  posix_spawnattr_t* attr) {
  char* args[12];
  char bufs[8][64];
  args_for(args, bufs, label, fds, n);
  fflush(stdout);
  pid_t pid;
  int err = posix_spawn(&pid, g_self, fa, attr, args, environ);
  int st = 0;
  if (err || waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st))
    REC(label, "child failed (%d)", err);
}

int main(int argc, char** argv) {
  if (argc > 2 && !strcmp(argv[1], "report")) return report(argc, argv);
  if (argc > 1 && !strcmp(argv[1], "wait")) {  // until the parent closes its end of stdin
    char c;
    while (read(0, &c, 1) > 0) {}
    return 0;
  }
  uint32_t size = sizeof g_self;
  if (_NSGetExecutablePath(g_self, &size) != 0) return 1;

  int plain = open("/dev/null", O_RDONLY);
  int byfcntl = open("/dev/null", O_RDONLY);
  REC("F_SETFD", "%d", fcntl(byfcntl, F_SETFD, FD_CLOEXEC));
  int byioctl = open("/dev/null", O_RDONLY);
  REC("FIOCLEX", "%d", ioctl(byioctl, FIOCLEX));
  int byopen = open("/dev/null", O_RDONLY | O_CLOEXEC);
  int dupped = dup(byopen);
  int p[2];
  REC("pipe", "%d", pipe(p));
  ioctl(p[0], FIOCLEX);
  ioctl(p[1], FIOCLEX);
  int fds[] = {plain, byfcntl, byioctl, byopen, dupped, p[0], p[1]};
  const int n = sizeof fds / sizeof fds[0];
  REC("flags before", "%d %d %d %d %d", fcntl(plain, F_GETFD), fcntl(byfcntl, F_GETFD),
      fcntl(byioctl, F_GETFD), fcntl(byopen, F_GETFD), fcntl(dupped, F_GETFD));

  // 0 plain, 1 fcntl, 2 FIOCLEX, 3 O_CLOEXEC, 4 a dup of 3, 5 and 6 a FIOCLEX pipe.
  fork_exec("fork+execv", fds, n);
  spawn("posix_spawn", fds, n, NULL, NULL);

  // File actions: a dup2 of 1 onto itself (XNU still closes it), an inherit of 2, an open with
  // O_CLOEXEC at 40 (both kept, no longer close-on-exec).
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_adddup2(&fa, byfcntl, byfcntl);
  posix_spawn_file_actions_addinherit_np(&fa, byioctl);
  posix_spawn_file_actions_addopen(&fa, 40, "/dev/null", O_RDONLY | O_CLOEXEC, 0);
  int named[] = {byfcntl, byioctl, 40, byopen};
  spawn("file actions", named, 4, &fa, NULL);
  posix_spawn_file_actions_destroy(&fa);

  // POSIX_SPAWN_CLOEXEC_DEFAULT: what no action names is closed, close-on-exec or not. Kept:
  // stdout (for the records), an inherit of 0, a dup2 of 3 to 41, an open with O_CLOEXEC
  // at 42; closed: 1 and 4 (a plain dup).
  posix_spawnattr_t attr;
  posix_spawnattr_init(&attr);
  posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT);
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_addinherit_np(&fa, 1);
  posix_spawn_file_actions_addinherit_np(&fa, plain);
  posix_spawn_file_actions_adddup2(&fa, byopen, 41);
  posix_spawn_file_actions_addopen(&fa, 42, "/dev/null", O_RDONLY | O_CLOEXEC, 0);
  int defaults[] = {plain, byfcntl, dupped, 41, 42};
  spawn("cloexec default", defaults, 5, &fa, &attr);
  posix_spawn_file_actions_destroy(&fa);
  posix_spawnattr_destroy(&attr);

  // No descriptor past the table: a dup2 there is EBADF, an F_DUPFD from there EINVAL. Under
  // a limit of 1024 on XNU; ikernel's table ends below its own descriptors, at 2000, where a
  // close-on-exec one would be missed by the exec.
  struct rlimit nofile = {1024, 0};
  struct rlimit was;
  getrlimit(RLIMIT_NOFILE, &was);
  nofile.rlim_max = was.rlim_max;
  REC("setrlimit 1024", "%d", setrlimit(RLIMIT_NOFILE, &nofile));
  errno = 0;
  int r = dup2(byfcntl, 2500);
  REC("dup2 to 2500", "%d errno %d", r < 0 ? -1 : 0, errno);
  errno = 0;
  r = fcntl(byfcntl, F_DUPFD_CLOEXEC, 2500);
  REC("F_DUPFD_CLOEXEC from 2500", "%d errno %d", r < 0 ? -1 : 0, errno);
  errno = 0;
  r = fcntl(byfcntl, F_DUPFD, 2500);
  REC("F_DUPFD from 2500", "%d errno %d", r < 0 ? -1 : 0, errno);
  // Under a limit, an F_DUPFD from 0 still gives the lowest free number, even when that is the
  // last one the limit leaves.
  int lowest = dup(plain);
  close(lowest);
  struct rlimit last = {(rlim_t)lowest + 1, was.rlim_max};
  REC("setrlimit just past the lowest free", "%d", setrlimit(RLIMIT_NOFILE, &last));
  r = fcntl(plain, F_DUPFD, 0);
  REC("F_DUPFD from 0, the last number", "%d", r == lowest);
  if (r >= 0) close(r);
  struct rlimit roomy = {(rlim_t)lowest + 8, was.rlim_max};
  setrlimit(RLIMIT_NOFILE, &roomy);
  r = fcntl(plain, F_DUPFD, 0);
  REC("F_DUPFD from 0, the lowest free", "%d", r == lowest);
  if (r >= 0) close(r);
  setrlimit(RLIMIT_NOFILE, &was);

  // Under a limit past 2500 the numbers up there are the guest's too (ikernel keeps its own
  // from 2000): a dup2 names one, an F_DUPFD from an occupied 1999 finds the next free, and an
  // exec closes those marked close-on-exec and keeps the others, as below 2000. With nothing
  // free below a limit just past that one, an F_DUPFD is EMFILE.
  struct rlimit wide = {4096, was.rlim_max};
  REC("setrlimit 4096", "%d", setrlimit(RLIMIT_NOFILE, &wide));
  errno = 0;
  r = dup2(plain, 2500);
  REC("dup2 to 2500 under 4096", "%d errno %d", r, errno);
  REC("2500 flags", "%d", fcntl(2500, F_GETFD));
  REC("FIOCLEX 2500", "%d", ioctl(2500, FIOCLEX));
  r = dup2(plain, 2600);
  REC("dup2 to 2600", "%d", r);
  r = dup2(plain, 1999);
  REC("dup2 to 1999", "%d", r);
  const int above = fcntl(plain, F_DUPFD_CLOEXEC, 1999);
  REC("F_DUPFD_CLOEXEC from 1999", "above 1999 %d, flags %d", above > 1999, fcntl(above, F_GETFD));
  int high[] = {2500, 2600, 1999, above};
  // 0 2500 close-on-exec, 1 2600 not, 2 1999 not, 3 the F_DUPFD_CLOEXEC one.
  fork_exec("high fork+execv", high, 4);
  spawn("high posix_spawn", high, 4, NULL, NULL);
  posix_spawnattr_init(&attr);
  posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT);
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_addinherit_np(&fa, 1);
  posix_spawn_file_actions_addinherit_np(&fa, 2600);
  spawn("high cloexec default", high, 4, &fa, &attr);
  posix_spawn_file_actions_destroy(&fa);
  posix_spawnattr_destroy(&attr);
  // An open the system numbers past 1999 (every number below taken) is the guest's as well: a
  // dup2 replaces it, and an exec closes it once it is close-on-exec.
  static int opened[2100];
  int nopened = 0, past = -1;
  while (nopened < 2100) {
    int f = open("/dev/null", O_RDONLY);
    if (f < 0) break;
    opened[nopened++] = f;
    if (f > 1999) {
      past = f;
      break;
    }
  }
  REC("open past 1999", "%d", past > 1999);
  REC("dup2 onto it", "%d", past > 1999 && dup2(plain, past) == past);
  REC("FIOCLEX it", "%d", ioctl(past, FIOCLEX));
  int pastv[] = {past};
  fork_exec("open past 1999", pastv, 1);
  // So is a pipe2 pair numbered there: a dup2 replaces one end, and the exec closes both.
  int pair2[2] = {-1, -1};
  REC("pipe2 past 1999", "%d", pipe2(pair2, O_CLOEXEC) == 0 && pair2[0] > 1999 && pair2[1] > 1999);
  REC("dup2 onto its write end", "%d", pair2[1] > 1999 && dup2(plain, pair2[1]) == pair2[1]);
  REC("FIOCLEX that end", "%d", ioctl(pair2[1], FIOCLEX));
  fork_exec("pipe2 past 1999", pair2, 2);
  close(pair2[0]);
  close(pair2[1]);
  for (int i = 0; i < nopened; ++i) close(opened[i]);

  // A record lock on a file outlives a failed F_DUPFD of its descriptor: no duplicate of the
  // file was made and closed (Linux drops a process's locks on a file at any close of it).
  char lockname[] = "/tmp/cloexec-lock.XXXXXX";
  int locked = mkstemp(lockname);
  struct flock lk = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
  REC("lock the file", "%d", locked >= 0 ? fcntl(locked, F_SETLK, &lk) : -1);
  struct rlimit tight = {(rlim_t)above + 1, was.rlim_max};
  REC("setrlimit past it", "%d", setrlimit(RLIMIT_NOFILE, &tight));
  errno = 0;
  r = fcntl(plain, F_DUPFD, 1999);
  REC("F_DUPFD from 1999, none free", "%d errno %d", r < 0 ? -1 : 0, errno);
  errno = 0;
  r = fcntl(locked, F_DUPFD, 1999);
  REC("F_DUPFD of the locked file, none free", "%d errno %d", r < 0 ? -1 : 0, errno);
  fflush(stdout);
  pid_t checker = fork();
  if (checker == 0) {  // another process asks who holds the file
    struct flock q = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    _exit(fcntl(locked, F_GETLK, &q) == 0 && q.l_type == F_WRLCK && q.l_pid == getppid() ? 0 : 1);
  }
  int checked = -1;
  REC("lock after EMFILE", "held %d",
      checker > 0 && waitpid(checker, &checked, 0) == checker && WIFEXITED(checked) && !WEXITSTATUS(checked));
  close(locked);
  unlink(lockname);
  close(2500);
  close(2600);
  close(1999);
  close(above);
  setrlimit(RLIMIT_NOFILE, &was);

  // The parent's ends stay as they were.
  REC("parent after", "%d %d", fcntl(byfcntl, F_GETFD), fcntl(p[1], F_GETFD));

  // The helper's exec closes the pipe's write end: the parent's read sees EOF while the
  // helper still runs (it waits on its stdin, which the parent holds open).
  int in[2];
  pipe(in);
  ioctl(in[1], FIOCLEX);  // the waiter's stdin ends when the parent closes this
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_adddup2(&fa, in[0], 0);
  char* waiter[] = {g_self, "wait", NULL};
  pid_t pid;
  int err = posix_spawn(&pid, g_self, &fa, NULL, waiter, environ);
  posix_spawn_file_actions_destroy(&fa);
  close(in[0]);
  close(p[1]);
  char c;
  REC("spawn waiter", "%d", err);
  // Bounded: a write end the exec kept would leave the read waiting for good.
  struct pollfd ready = {p[0], POLLIN, 0};
  if (poll(&ready, 1, 20000) == 1) {
    REC("read after exec", "%zd", read(p[0], &c, 1));
  } else {
    REC("read after exec", "timed out");
    if (!err) kill(pid, SIGKILL);
  }
  close(in[1]);
  int st = 0;
  REC("waiter ended", "%d", !err && waitpid(pid, &st, 0) == pid && WIFEXITED(st) ? WEXITSTATUS(st) : -1);
  ABI_END();
  return 0;
}
