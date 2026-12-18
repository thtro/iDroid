// SPDX-License-Identifier: GPL-3.0-or-later
// Android arm64, run as shell root for one bounded GPU host or WindowServer
// benchmark. Only touch the existing threads. Keep their /proc directories open
// to distinguish a recycled tid, and leave Android's policy and priority alone.
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

struct attr {
  uint32_t size, policy;
  uint64_t flags;
  int32_t nice;
  uint32_t priority;
  uint64_t runtime, deadline, period;
  uint32_t min, max;
};
static int clamp_min(int tid, unsigned min) {
  // KEEP_POLICY | KEEP_PARAMS | UTIL_CLAMP_MIN.
  struct attr a = {.size = sizeof a, .flags = 0x08 | 0x10 | 0x20, .min = min};
  return syscall(SYS_sched_setattr, tid, &a, 0);
}
static volatile sig_atomic_t stop;
static void finish(int sig) {
  (void)sig;
  stop = 1;
}

// Aggregate CPU time across WindowServer's threads. Sample only its own stat
// file.
static long long ticks(int fd) {
  char line[1024];
  ssize_t n = pread(fd, line, sizeof line - 1, 0);
  if (n <= 0) return -1;
  line[n] = 0;
  char *p = strrchr(line, ')');
  long long user, system;
  if (!p ||
      sscanf(p + 1, " %*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %lld %lld",
             &user, &system) != 2)
    return -1;
  return user + system;
}

int main(int argc, char **argv) {
  if ((argc != 3 && argc != 4) ||
      (strcmp(argv[2], "auto") && strcmp(argv[2], "big") &&
       strcmp(argv[2], "boost"))) {
    fprintf(stderr, "usage: s11-sched PID big|boost|auto [seconds]\n");
    return 2;
  }
  int pid = atoi(argv[1]), big = !strcmp(argv[2], "big");
  int automatic = !strcmp(argv[2], "auto");
  int seconds = argc == 4 ? atoi(argv[3]) : 11;
  if (seconds < 1 || seconds > 3600 || (argc == 4 && !automatic)) return 2;
  char path[128], exe[512];
  snprintf(path, sizeof path, "/proc/%d/exe", pid);
  ssize_t len = readlink(path, exe, sizeof exe - 1);
  if (len <= 0) return 2;
  exe[len] = 0;
  if (!strstr(exe, "/dev.idroid.panel-")) return 2;
  if (!strstr(exe, "/lib/arm64/libgpuhost.so")) {
    if (!strstr(exe, "/lib/arm64/libikernel.so")) return 2;
    snprintf(path, sizeof path, "/proc/%d/comm", pid);
    FILE *f = fopen(path, "r");
    char name[32];
    if (!f || !fgets(name, sizeof name, f) || strcmp(name, "WindowServer\n"))
      return 2;
    fclose(f);
  } else if (automatic)
    return 2;
  snprintf(path, sizeof path, "/proc/%d/stat", pid);
  int statfd = open(path, O_RDONLY);
  if (statfd < 0) return 2;
  snprintf(path, sizeof path, "/proc/%d/task", pid);
  DIR *tasks = opendir(path);
  if (!tasks) return 2;
  struct saved {
    int tid, fd;
    cpu_set_t mask;
    unsigned min;
  } saved[256];
  int n = 0, failed = 0;
  signal(SIGTERM, finish);
  signal(SIGINT, finish);
  signal(SIGHUP, finish);
  struct dirent *entry;
  while (!stop && n < 256 && (entry = readdir(tasks))) {
    int t = atoi(entry->d_name);
    if (!t) continue;
    int fd = openat(dirfd(tasks), entry->d_name, O_DIRECTORY | O_RDONLY);
    if (fd < 0) continue;
    struct attr a = {0};
    cpu_set_t allowed;
    if (syscall(SYS_sched_getattr, t, &a, sizeof a, 0) ||
        sched_getaffinity(t, sizeof allowed, &allowed)) {
      close(fd);
      continue;
    }
    saved[n] = (struct saved){t, fd, allowed, a.min};
    if (automatic) {
      n++;
      continue;
    }
    for (int i = 0; i < 4; i++) CPU_CLR(i, &allowed);
    if (big ? sched_setaffinity(t, sizeof allowed, &allowed)
            : clamp_min(t, a.min > 384 ? a.min : 384)) {
      perror("apply");
      close(fd);
      failed++;
    } else
      n++;
  }
  closedir(tasks);
  printf("%s applied=%d failed=%d\n", argv[2], n, failed);
  fflush(stdout);
  if (automatic) {
    // At least 10% of one core in a 200 ms interval. Release after 1 s quiet.
    long long prev = ticks(statfd);
    int hold = 0, on = 0, active = 0;
    for (int i = 0; i < seconds * 5 && !stop && prev >= 0; i++) {
      usleep(200000);
      long long cur = ticks(statfd);
      if (cur < 0) break;
      if ((cur - prev) * 50 >= sysconf(_SC_CLK_TCK))
        hold = 5;
      else if (hold)
        hold--;
      prev = cur;
      active += !!hold;
      if (on == !!hold) continue;
      on = !!hold;
      for (int j = 0; j < n; j++) {
        struct saved s = saved[j];
        if (s.min < 384 && !faccessat(s.fd, "status", F_OK, 0) &&
            clamp_min(s.tid, on ? 384 : s.min))
          failed++;
      }
    }
    printf("active intervals=%d of %d\n", active, seconds * 5);
  } else
    for (int i = 0; i < 110 && !stop; i++) usleep(100000);
  close(statfd);
  if (!n) return 1;
  while (n) {
    struct saved s = saved[--n];
    if (!faccessat(s.fd, "status", F_OK, 0) &&
        (big ? sched_setaffinity(s.tid, sizeof s.mask, &s.mask)
             : clamp_min(s.tid, s.min))) {
      perror("restore");
      failed++;
    }
    close(s.fd);
  }
  return failed != 0;
}
