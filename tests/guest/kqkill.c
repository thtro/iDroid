// SPDX-License-Identifier: GPL-3.0-or-later
// A child killed with SIGKILL (by pid, then through its process group) never says
// it exits. Its parent must still see NOTE_EXIT promptly, without waiting for an
// unrelated process event or the once-a-second look for dead children.
#include <signal.h>
#include <stdio.h>
#include <sys/event.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static double now_ms(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

int main(void) {
  int q = kqueue();
  for (int group = 0; group < 2; ++group) {
    double worst = 0;
    for (int i = 0; i < 20; ++i) {
      int ready[2];
      if (pipe(ready)) return 1;
      pid_t child = fork();
      if (child < 0) return 1;
      if (!child) {
        setpgid(0, 0);
        write(ready[1], "x", 1);
        for (;;) pause();
      }
      char b;
      close(ready[1]);
      if (read(ready[0], &b, 1) != 1) return 1;
      close(ready[0]);
      struct kevent e;
      EV_SET(&e, child, EVFILT_PROC, EV_ADD, NOTE_EXIT, 0, NULL);
      if (kevent(q, &e, 1, NULL, 0, NULL)) return 1;
      double start = now_ms();
      if (kill(group ? -child : child, SIGKILL)) return 1;
      struct timespec timeout = {3, 0};
      if (kevent(q, NULL, 0, &e, 1, &timeout) != 1 || e.ident != (uintptr_t)child ||
          !(e.fflags & NOTE_EXIT)) {
        printf("no exit event for a killed %s\n", group ? "group" : "process");
        return 1;
      }
      double took = now_ms() - start;
      if (took > worst) worst = took;
      int status;
      if (waitpid(child, &status, 0) != child || !WIFSIGNALED(status)) return 1;
    }
    printf("%s kill to exit event, worst of 20: %.1f ms\n", group ? "group" : "pid", worst);
    if (worst > 500) return 1;
  }
  puts("done");
  return 0;
}
