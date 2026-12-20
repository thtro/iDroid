// SPDX-License-Identifier: GPL-3.0-or-later

// Descriptors made while another thread forks: with every number below 2000 taken, threads
// keep making close-on-exec descriptors past it (a loopback accept, a descriptor received with
// SCM_RIGHTS, a FIFO's open that waits, a PF_SYSTEM event socket, pipe2, F_DUPFD under a
// limit of the guest's own) while the main
// thread forks and execs. Each made descriptor's file goes to a log, which the new image
// checks its descriptors against: whatever the moment the fork copied one, it is the
// guest's there (see check). Then the main thread forks alone, many times, beside threads
// that make event sockets. A fork or a child that never returns (a lock taken in the wrong
// order, or inherited held) ends the test by its alarm.
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <netinet/in.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static const char* g_log;
static atomic_int g_stop;
static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;

// Records a made descriptor's file, before it is used or closed.
static void made(int fd) {
  struct stat st;
  if (fd < 0 || fstat(fd, &st)) return;
  pthread_mutex_lock(&g_log_lock);
  int log = open(g_log, O_WRONLY | O_APPEND | O_CLOEXEC);
  if (log >= 0) {
    char line[64];
    int n = snprintf(line, sizeof line, "%lld %llu\n", (long long)st.st_dev, (unsigned long long)st.st_ino);
    write(log, line, (size_t)n);
    close(log);
  }
  pthread_mutex_unlock(&g_log_lock);
}

// In the new image, a descriptor that is one of the logged files was copied by the fork. It
// must be the guest's: not close-on-exec (the exec closed those), and a dup2 can replace
// it. One the kernel took for its own, however the fork caught it, fails both.
static int check(const char* log) {
  usleep(50000);  // a maker still writing its line
  FILE* f = fopen(log, "r");
  if (!f) return 2;
  static long long devs[400000];
  static unsigned long long inos[400000];
  int n = 0;
  while (n < 400000 && fscanf(f, "%lld %llu", &devs[n], &inos[n]) == 2) ++n;
  fclose(f);
  for (int fd = 3; fd < 4096; ++fd) {
    struct stat st;
    if (fstat(fd, &st)) continue;
    for (int i = 0; i < n; ++i) {
      if ((long long)st.st_dev != devs[i] || (unsigned long long)st.st_ino != inos[i]) continue;
      int flags = fcntl(fd, F_GETFD);
      if (flags >= 0 && (flags & FD_CLOEXEC)) {
        printf("descriptor %d survived the exec though close-on-exec\n", fd);
        return 1;
      }
      if (dup2(0, fd) != fd) {
        printf("descriptor %d cannot be replaced: errno %d\n", fd, errno);
        return 1;
      }
      break;
    }
  }
  return 0;
}

static struct sockaddr_in g_addr;  // a loopback listener: shell targets can refuse a path socket

// Closes a connection by reset (SO_LINGER 0), so that neither end leaves its port in
// TIME_WAIT: a test that runs after this one may need a port from the same range.
static void reset_close(int fd) {
  struct linger now = {1, 0};
  setsockopt(fd, SOL_SOCKET, SO_LINGER, &now, sizeof now);
  close(fd);
}

static void* acceptor(void* arg) {
  int ls = *(int*)arg;
  while (!atomic_load(&g_stop)) {
    int c = accept(ls, NULL, NULL);
    if (c < 0) continue;
    fcntl(c, F_SETFD, FD_CLOEXEC);
    made(c);
    reset_close(c);
  }
  return NULL;
}

static void* connector(void* arg) {
  (void)arg;
  while (!atomic_load(&g_stop)) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) continue;
    fcntl(s, F_SETFD, FD_CLOEXEC);
    made(s);
    connect(s, (struct sockaddr*)&g_addr, sizeof g_addr);
    reset_close(s);
    usleep(2000);
  }
  return NULL;
}

static void* receiver(void* arg) {
  int sock = *(int*)arg;
  while (!atomic_load(&g_stop)) {
    char byte;
    struct iovec iov = {&byte, 1};
    union {
      struct cmsghdr h;
      char buf[CMSG_SPACE(sizeof(int))];
    } u;
    struct msghdr msg = {0};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = u.buf;
    msg.msg_controllen = sizeof u.buf;
    if (recvmsg(sock, &msg, 0) <= 0) continue;
    struct cmsghdr* c = CMSG_FIRSTHDR(&msg);
    if (c && c->cmsg_type == SCM_RIGHTS) {
      int fd;
      memcpy(&fd, CMSG_DATA(c), sizeof fd);
      fcntl(fd, F_SETFD, FD_CLOEXEC);
      made(fd);
      close(fd);
    }
  }
  return NULL;
}

static void* sender(void* arg) {
  int sock = *(int*)arg;
  while (!atomic_load(&g_stop)) {
    int p[2];
    if (pipe(p)) continue;
    made(p[0]);
    made(p[1]);
    char byte = 1;
    struct iovec iov = {&byte, 1};
    union {
      struct cmsghdr h;
      char buf[CMSG_SPACE(sizeof(int))];
    } u;
    memset(&u, 0, sizeof u);
    struct msghdr msg = {0};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = u.buf;
    msg.msg_controllen = sizeof u.buf;
    struct cmsghdr* c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &p[0], sizeof(int));
    sendmsg(sock, &msg, 0);
    close(p[0]);
    close(p[1]);
    usleep(200);
  }
  return NULL;
}

static char g_fifo[256];

static void* fifo_reader(void* arg) {
  (void)arg;
  while (!atomic_load(&g_stop)) {
    int fd = open(g_fifo, O_RDONLY | O_CLOEXEC);  // waits for a writer
    if (fd < 0) continue;
    made(fd);
    close(fd);
  }
  return NULL;
}

static void* fifo_writer(void* arg) {
  (void)arg;
  while (!atomic_load(&g_stop)) {
    int fd = open(g_fifo, O_WRONLY | O_CLOEXEC);  // waits for a reader
    if (fd < 0) continue;
    made(fd);
    close(fd);
    usleep(200);
  }
  return NULL;
}

static void* events(void* arg) {
  (void)arg;
  while (!atomic_load(&g_stop)) {
    int fd = socket(32 /* PF_SYSTEM */, SOCK_RAW, 1 /* SYSPROTO_EVENT */);
    if (fd < 0) {
      usleep(1000);
      continue;
    }
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    made(fd);
    close(fd);
  }
  return NULL;
}

// F_DUPFD under a limit the guest lowered (below the system's own): the system cannot
// number it past that limit, so it finds the lowest free number first.
static atomic_int g_dups, g_dup_errno;

static void* dups(void* arg) {
  int src = *(int*)arg;
  while (!atomic_load(&g_stop)) {
    int fd = fcntl(src, F_DUPFD_CLOEXEC, 0);
    if (fd < 0) {  // none should fail: the limit leaves room
      atomic_store(&g_dup_errno, errno);
      break;
    }
    made(fd);
    close(fd);
    atomic_fetch_add(&g_dups, 1);
  }
  return NULL;
}

static void* pipes(void* arg) {
  (void)arg;
  while (!atomic_load(&g_stop)) {
    int p[2];
    if (pipe2(p, O_CLOEXEC)) continue;
    made(p[0]);
    made(p[1]);
    close(p[0]);
    close(p[1]);
  }
  return NULL;
}

int main(int argc, char** argv) {
  if (argc == 3 && !strcmp(argv[1], "check")) return check(argv[2]);
  alarm(120);
  char dir[] = "/tmp/forkcreate.XXXXXX";
  if (!mkdtemp(dir)) return 1;
  static char log[256];
  snprintf(log, sizeof log, "%s/made", dir);
  g_log = log;
  close(open(log, O_CREAT | O_WRONLY | O_CLOEXEC, 0600));
  snprintf(g_fifo, sizeof g_fifo, "%s/fifo", dir);
  const int fifo = mkfifo(g_fifo, 0600) == 0;  // a target may refuse FIFOs: no FIFO threads then
  g_addr.sin_family = AF_INET;
  g_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  int ls = socket(AF_INET, SOCK_STREAM, 0);
  socklen_t alen = sizeof g_addr;
  if (ls < 0 || bind(ls, (struct sockaddr*)&g_addr, sizeof g_addr) || listen(ls, 64) ||
      getsockname(ls, (struct sockaddr*)&g_addr, &alen))
    return 1;
  fcntl(ls, F_SETFD, FD_CLOEXEC);
  int pair[2];
  if (socketpair(AF_UNIX, SOCK_DGRAM, 0, pair)) return 1;
  fcntl(pair[0], F_SETFD, FD_CLOEXEC);
  fcntl(pair[1], F_SETFD, FD_CLOEXEC);

  // Every number below 2000 taken (close-on-exec, so the new images do not have them).
  // A limit of the guest's own, room for the 2000 and the made ones, and below the one it
  // starts with (the host's, at most 32768): the dups thread's F_DUPFD then takes the
  // lowered-limit path, which only a limit under the host's does.
  struct rlimit nofile;
  getrlimit(RLIMIT_NOFILE, &nofile);
  const rlim_t want = nofile.rlim_cur - 1 < 8192 ? nofile.rlim_cur - 1 : 8192;
  if (want < 3000) {
    printf("limit %llu: no room for a lower one of at least 3000\n", (unsigned long long)nofile.rlim_cur);
    return 1;
  }
  nofile.rlim_cur = want;
  if (setrlimit(RLIMIT_NOFILE, &nofile)) {
    printf("setrlimit %llu: errno %d\n", (unsigned long long)want, errno);
    return 1;
  }
  static int fill[2100];
  int nfill = 0;
  for (;;) {
    int fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 1;
    fill[nfill++] = fd;
    if (fd >= 1999) break;
  }

  pthread_t t[9];
  pthread_create(&t[0], NULL, acceptor, &ls);
  pthread_create(&t[1], NULL, connector, NULL);
  pthread_create(&t[2], NULL, receiver, &pair[0]);
  pthread_create(&t[3], NULL, sender, &pair[1]);
  if (fifo) {
    pthread_create(&t[4], NULL, fifo_reader, NULL);
    pthread_create(&t[5], NULL, fifo_writer, NULL);
  }
  pthread_create(&t[6], NULL, events, NULL);
  pthread_create(&t[7], NULL, pipes, NULL);
  pthread_create(&t[8], NULL, dups, &pair[1]);

  int failed = 0;
  for (int i = 0; i < 300 && !failed; ++i) {
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
      char* args[] = {argv[0], "check", log, NULL};
      execv(argv[0], args);
      _exit(3);
    }
    int st = 0;
    if (pid < 0 || waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st)) {
      printf("fork %d: child %s %d\n", i, WIFEXITED(st) ? "exit" : "signal",
             WIFEXITED(st) ? WEXITSTATUS(st) : WTERMSIG(st));
      failed = 1;
    }
  }
  // Then forks alone, many, while four more threads make PF_SYSTEM event sockets as fast as
  // they can: each child only exits. A fork's locks taken in the wrong order hang the fork;
  // a lock a child inherits held hangs the child.
  pthread_t ev[4];
  for (int i = 0; i < 4 && !failed; ++i) pthread_create(&ev[i], NULL, events, NULL);
  for (int i = 0; i < 1000 && !failed; ++i) {
    pid_t pid = fork();
    if (pid == 0) _exit(0);
    int st = 0;
    if (pid < 0 || waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st)) {
      printf("plain fork %d failed\n", i);
      failed = 1;
    }
  }
  atomic_store(&g_stop, 1);
  if (atomic_load(&g_dup_errno) || !atomic_load(&g_dups)) {
    printf("F_DUPFD under the lowered limit: %d made, errno %d\n", atomic_load(&g_dups),
           atomic_load(&g_dup_errno));
    failed = 1;
  }
  if (failed) return 1;
  puts("done");
  fflush(stdout);
  _exit(0);  // the makers may be waiting in accept, recvmsg or a FIFO's open
}
