// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <mutex>
#include <new>
#include <shared_mutex>

namespace idroid::fileport {

// High host descriptors must fit before log initialization and the first fork.
inline constexpr int kPrivate = 2000;
inline constexpr rlim_t kOpenFiles = 32768;
bool raise_open_files(rlimit& was, rlimit& now);

// ikernel's own descriptors that no subsystem's list names (trap::kernel_fd has those): the
// host links' and the devices' (host_fd), the GPU client's connections (host_fd, move_up), the
// IOKit packages' (own). One bit a number, set when such a descriptor is made and cleared
// when it is closed (close_own). A number counts only while it is open, and the guest's own
// descriptors clear it (disown, when the guest is given one there), so a record left by a
// close elsewhere cannot make a guest's descriptor ikernel's. Every other descriptor, at any
// number, is the guest's. Without a lock: a fork copies it as it is.
inline constexpr int kOwnEnd = static_cast<int>(kOpenFiles);
inline std::atomic<uint64_t> g_own[kOwnEnd / 64];

inline void own(int fd) {
  if (fd >= 0 && fd < kOwnEnd)
    g_own[fd / 64].fetch_or(uint64_t{1} << (fd % 64), std::memory_order_acq_rel);
}

inline void disown(int fd) {
  if (fd >= 0 && fd < kOwnEnd)
    g_own[fd / 64].fetch_and(~(uint64_t{1} << (fd % 64)), std::memory_order_acq_rel);
}

inline bool kernel_owned(int fd) {
  return fd >= 0 && fd < kOwnEnd &&
         (g_own[fd / 64].load(std::memory_order_acquire) & (uint64_t{1} << (fd % 64))) &&
         fcntl(fd, F_GETFD) >= 0;
}

// Closes one of ikernel's own descriptors: its record first, as the number is free from the
// start of the close. Both under making(), shared: an exec's sweep, which takes it
// exclusively, never finds the descriptor open and unrecorded between the two.
inline int close_own(int fd);

// Held shared while one of ikernel's threads makes a descriptor and moves it above the
// guest's range, and exclusively by an exec's sweeps of that range (trap::close_on_exec, a
// spawn's POSIX_SPAWN_CLOEXEC_DEFAULT): a sweep never finds one of ikernel's on its way up,
// and never closes a number such a thread still means to close itself. A forked child
// starts with a new one (renew_after_fork).
inline std::shared_mutex& making() {
  static std::shared_mutex m;
  return m;
}

// Held exclusively by such a thread from making its descriptor until it is above the
// guest's range (Placing), and shared by the guest's own close, dup2 and dup3 of a number
// (trap::close_guest_slot, replace_guest_slot). The guest can name any number, also the one
// ikernel's descriptor has for that moment: its close would close ikernel's, and its dup2
// would put a file of its own there that ikernel then moved up as its own and closed. Taken
// after making(), never before it (an exec's sweep closes under making()).
inline std::shared_mutex& placing() {
  static std::shared_mutex m;
  return m;
}

// Right after fork, in the child: the threads that held either lock are the parent's, and
// a copy may even have its inner mutex held by a thread that was waiting for it.
inline void renew_after_fork() {
  new (&making()) std::shared_mutex();
  new (&placing()) std::shared_mutex();
}

// Where no number above the guest's range is free (a host limit at or below kPrivate, or
// all of them taken), a helper's descriptor stays in the guest's range, recorded with the
// file it names (keep_low). The sweeps leave a number that still names that file
// (kept_low, in trap::kernel_fd). Once ikernel closes it and the guest gets the number, the
// number names another file, and is the guest's again.
struct LowRecord {
  struct Entry {
    bool set = false;
    dev_t dev = 0;
    ino_t ino = 0;
  };
  std::mutex lock;
  Entry at[kPrivate];
};

inline LowRecord& low_record() {
  static LowRecord record;
  return record;
}

inline void keep_low(int fd) {
  struct stat st;
  if (fd < 0 || fd >= kPrivate || fstat(fd, &st)) return;
  LowRecord& r = low_record();
  std::lock_guard<std::mutex> hold(r.lock);
  r.at[fd] = {true, st.st_dev, st.st_ino};
}

inline bool kept_low(int fd) {
  if (fd < 0 || fd >= kPrivate) return false;
  LowRecord& r = low_record();
  LowRecord::Entry was;
  {
    std::lock_guard<std::mutex> hold(r.lock);
    was = r.at[fd];
  }
  struct stat st;
  return was.set && !fstat(fd, &st) && st.st_dev == was.dev && st.st_ino == was.ino;
}

inline int close_own(int fd) {
  std::shared_lock<std::shared_mutex> hold(making());
  disown(fd);
  return ::close(fd);
}

// Held by one of ikernel's threads from making its descriptors until they are above the
// guest's range (move_up): making() shared, placing() exclusively. Nothing made under it
// may wait (a connect, a reply): make the descriptor here and use it after.
class Placing {
 public:
  Placing() : hold_(making()), place_(placing()) {}
  Placing(const Placing&) = delete;
  Placing& operator=(const Placing&) = delete;

 private:
  std::shared_lock<std::shared_mutex> hold_;
  std::unique_lock<std::shared_mutex> place_;
};

// Moves a descriptor ikernel keeps for itself above the guest's range, under a Placing: an
// exec closes the guest's close-on-exec descriptors below kPrivate, a spawn's
// POSIX_SPAWN_CLOEXEC_DEFAULT all it is not told to keep, and a number left there can name
// a guest's file later. The moved descriptor is close-on-exec. Where no number up there is
// free (a host limit at or below kPrivate, or all of them taken), `fd` stays where it is,
// recorded (keep_low).
inline int move_up(int fd) {
  if (fd < 0) return fd;
  if (fd >= kPrivate) {
    own(fd);
    return fd;
  }
  const int high = fcntl(fd, F_DUPFD_CLOEXEC, kPrivate);
  if (high < 0) {
    keep_low(fd);
    return fd;
  }
  ::close(fd);
  own(high);
  return high;
}

// A descriptor for one of ikernel's own threads (a host link's listener, client, wake-up or
// lock file, a GPU connection): `make` creates it and it comes back above the guest's range
// (move_up). -1 with errno set where `make` fails. `make` must not wait. Where a thread
// makes more than one descriptor at once (a pipe, a socketpair), it holds a Placing itself.
template <class Make>
int host_fd(Make&& make) {
  Placing placing;
  return move_up(make());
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
