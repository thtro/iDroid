// SPDX-License-Identifier: GPL-3.0-or-later

// An fsevents watcher (the descriptor FSEVENTS_CLONE hands out) that a program keeps across
// its exec still waits for events in the new image: its read finds none (EAGAIN, nonblocking)
// rather than EOF. The descriptor's other end is ikernel's, and the exec leaves it open.
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

// <sys/fsevents.h> is the Mac's: struct fsevent_clone_args and FSEVENTS_CLONE.
struct clone_args {
  int8_t* event_list;
  int32_t num_events;
  int32_t event_queue_depth;
  int32_t* fd;
};
#define CLONE_REQUEST _IOW('s', 1, struct clone_args)

// No event yet: -1 with EAGAIN. EOF (0) is a watcher whose other end is gone.
static int waits(int fd, const char* when) {
  char c;
  errno = 0;
  ssize_t r = read(fd, &c, 1);
  if (r < 0 && errno == EAGAIN) return 1;
  printf("watcher %s: read %zd errno %d\n", when, r, errno);
  return 0;
}

int main(int argc, char** argv) {
  if (argc == 3 && !strcmp(argv[1], "after-exec")) {
    if (!waits(atoi(argv[2]), "after exec")) return 1;
    puts("done");
    return 0;
  }
  int dev = open("/dev/fsevents", O_RDONLY);
  int8_t events[1] = {0};
  int32_t watcher = -1;
  struct clone_args args = {events, 1, 16, &watcher};
  if (dev < 0 || ioctl(dev, CLONE_REQUEST, &args) != 0 || watcher < 0) {
    printf("FSEVENTS_CLONE: errno %d\n", errno);
    return 1;
  }
  close(dev);
  // Kept by the exec, and nonblocking so that a read without an event returns.
  if (fcntl(watcher, F_SETFD, 0) != 0 || fcntl(watcher, F_SETFL, O_NONBLOCK) != 0) return 1;
  if (!waits(watcher, "before exec")) return 1;
  char fd[16];
  snprintf(fd, sizeof fd, "%d", watcher);
  char* again[] = {argv[0], "after-exec", fd, NULL};
  execv(argv[0], again);
  printf("execv: errno %d\n", errno);
  return 1;
}
