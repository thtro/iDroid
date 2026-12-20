// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <fcntl.h>
#include <sys/resource.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <mutex>
#include <shared_mutex>

namespace idroid::fileport {

// High host descriptors must fit before log initialization and the first fork.
inline constexpr int kPrivate = 2000;
inline constexpr rlim_t kOpenFiles = 32768;
bool raise_open_files(rlimit& was, rlimit& now);

// The guest's own descriptors at kPrivate and above, which it gets by naming a number there
// (dup2, dup3, F_DUPFD) under an RLIMIT_NOFILE past it, or from a dup when all below are
// taken. Every other descriptor there is ikernel's. One bit a number, set and cleared
// without a lock (a fork cannot catch one held), and copied by fork with the rest.
inline constexpr int kGuestHighEnd = static_cast<int>(kOpenFiles);
inline std::atomic<uint64_t> g_guest_high[(kGuestHighEnd - kPrivate + 63) / 64];

inline bool guest_high(int fd) {
  if (fd < kPrivate || fd >= kGuestHighEnd) return false;
  const unsigned i = static_cast<unsigned>(fd - kPrivate);
  return g_guest_high[i / 64].load(std::memory_order_acquire) & (uint64_t{1} << (i % 64));
}

inline void set_guest_high(int fd, bool guest) {
  if (fd < kPrivate || fd >= kGuestHighEnd) return;
  const unsigned i = static_cast<unsigned>(fd - kPrivate);
  const uint64_t bit = uint64_t{1} << (i % 64);
  if (guest) g_guest_high[i / 64].fetch_or(bit, std::memory_order_acq_rel);
  else g_guest_high[i / 64].fetch_and(~bit, std::memory_order_acq_rel);
}

// Calls f(fd) for each of the guest's descriptors at kPrivate and above.
template <class F>
void each_guest_high(F&& f) {
  for (unsigned w = 0; w < sizeof g_guest_high / sizeof g_guest_high[0]; ++w) {
    uint64_t bits = g_guest_high[w].load(std::memory_order_acquire);
    while (bits) {
      const int b = __builtin_ctzll(bits);
      bits &= bits - 1;
      f(kPrivate + static_cast<int>(w * 64) + b);
    }
  }
}

// A descriptor ikernel keeps for itself goes above the guest's range: an exec closes the
// guest's close-on-exec descriptors below kPrivate, a spawn's POSIX_SPAWN_CLOEXEC_DEFAULT
// all it is not told to keep, and a number left there can name a guest's file later. The
// moved descriptor is close-on-exec; `fd` itself where it cannot be moved.
inline int above_guest(int fd) {
  if (fd < 0 || fd >= kPrivate) return fd;
  const int high = fcntl(fd, F_DUPFD_CLOEXEC, kPrivate);
  if (high < 0) return fd;
  ::close(fd);
  set_guest_high(high, false);  // ikernel's now, whatever the guest once had there
  return high;
}

// Held shared while a host thread makes a descriptor and moves it above the guest's range,
// and exclusively by an exec's sweep of that range (trap::close_on_exec): the sweep never
// finds one of ikernel's on its way up, and never closes a number such a thread still means
// to close itself. Taken exclusively over a fork, so a child never inherits it held.
inline std::shared_mutex& making() {
  static std::shared_mutex m;
  return m;
}

// A descriptor for one of ikernel's own threads (a host link's listener, client, wake-up or
// lock file): `make` creates it and it comes back above the guest's range. -1 with errno
// set where `make` fails, or where no number is free up there (EMFILE): a thread whose
// descriptor stayed in the guest's range would close or poll whatever file the guest has
// under that number once an exec swept it.
template <class Make>
int host_fd(Make&& make) {
  std::shared_lock<std::shared_mutex> hold(making());
  const int fd = make();
  if (fd < 0 || fd >= kPrivate) return fd;
  const int high = fcntl(fd, F_DUPFD_CLOEXEC, kPrivate);
  const int error = errno;
  ::close(fd);
  if (high < 0) errno = error == EINVAL ? EMFILE : error;
  else set_guest_high(high, false);
  return high;
}

// A descriptor for the guest (a dup, a socket, a pipe, an open that does not wait...),
// recorded as the guest's if the host numbered it at kPrivate or above. Made and recorded
// under making(), which fork takes exclusively, so a child never has the descriptor without
// the record, nor the record without the descriptor (close_guest_slot drops both under it
// too). `make` must not wait: a fork waiting for the lock holds back every other thread that
// makes one. A call that can wait (accept, a FIFO's open, a recvmsg) waits first and makes
// the descriptor only then (bsd_net's accept_socket and recvmsg, bsd.cpp's open_waiting).
// Not for a caller that holds making() itself: the exec's sweeps call the unlocked forms.
template <class Make>
int guest_fd(Make&& make) {
  std::shared_lock<std::shared_mutex> hold(making());
  const int fd = make();
  if (fd >= kPrivate) set_guest_high(fd, true);
  return fd;
}

// A number at kPrivate or above that one of ikernel's descriptors has: a guest's dup2 or
// dup3 there would replace it.
inline bool kernel_slot_high(int fd) {
  return fd >= kPrivate && !guest_high(fd) && fcntl(fd, F_GETFD) >= 0;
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
