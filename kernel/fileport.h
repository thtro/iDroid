// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <fcntl.h>
#include <sys/resource.h>
#include <unistd.h>

#include <cstdint>

namespace idroid::fileport {

// High host descriptors must fit before log initialization and the first fork.
inline constexpr int kPrivate = 2000;
inline constexpr rlim_t kOpenFiles = 32768;
bool raise_open_files(rlimit& was, rlimit& now);

// A descriptor ikernel keeps for itself goes above the guest's range: an exec closes the
// guest's close-on-exec descriptors below kPrivate, a spawn's POSIX_SPAWN_CLOEXEC_DEFAULT
// all it is not told to keep, and a number left there can name a guest's file later. The
// moved descriptor is close-on-exec; `fd` itself where it cannot be moved.
inline int above_guest(int fd) {
  if (fd < 0 || fd >= kPrivate) return fd;
  const int high = fcntl(fd, F_DUPFD_CLOEXEC, kPrivate);
  if (high < 0) return fd;
  ::close(fd);
  return high;
}
bool is_endpoint(int fd);
bool is_internal_fd(int fd);

// Called once before the first guest fork. Pidfd hosts need no relay.
void init(bool try_pidfd = true);
void before_fork();
void after_fork(bool child);
void collect();

// Keep an open file description for a Mach fileport, or return 0 with errno set.
uint64_t keep(int fd);
int copy(uint64_t key);
void port_gone(uint64_t key);

}  // namespace idroid::fileport
