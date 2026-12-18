// SPDX-License-Identifier: GPL-3.0-or-later

// A process forked while another of its threads is in vm.cpp's allocator or in
// make_shareable must still allocate and share memory itself (vm::before_fork and
// vm::share_before_fork, and their after_fork, as fork_guest calls them): launchd spawns while its other threads map
// memory, and a child that inherited one of those locks held stops for good. So must a child
// forked while a vm::move_shared waits for a change of mappings in another thread.
//   scripts/test-host.sh
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../../kernel/identity.h"
#include "../../kernel/log.h"
#include "../../kernel/memobj.h"
#include "../../kernel/vm.h"

namespace idroid {

uint32_t g_log_mask = 0;
void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
}
[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
  abort();
}

namespace identity {
bool mac() { return false; }
}  // namespace identity

namespace memobj {
bool prepare_write(uint64_t, uint64_t) { return false; }
void forget_region(uint64_t, uint64_t) {}
void on_unmap(uint64_t, uint64_t) {}
void on_protect(uint64_t, uint64_t, int) {}
void reset_local() {}
bool region(uint64_t, Region*) { return false; }
}  // namespace memobj

}  // namespace idroid

using namespace idroid;

static int failures;

static void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) ++failures;
}

static std::atomic<bool> g_stop{false};

// Marks a large range used and free again, over and over: the allocator's lock is held
// most of the time.
static void* mark_loop(void*) {
  constexpr uint64_t kAt = vm::kGuestLo + (1ull << 32), kLen = 1ull << 32;
  while (!g_stop.load(std::memory_order_relaxed)) {
    vm::mark(kAt, kLen, true);
    vm::mark(kAt, kLen, false);
  }
  return nullptr;
}

// Makes populated private memory shareable, over and over: its lock is held while the
// bytes move into the memory file.
static void* share_loop(void*) {
  constexpr size_t kLen = 16u << 20;
  while (!g_stop.load(std::memory_order_relaxed)) {
    void* m = mmap(nullptr, kLen, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) break;
    memset(m, 0x5A, kLen);
    vm::make_shareable(reinterpret_cast<uint64_t>(m), kLen, PROT_READ | PROT_WRITE);
    munmap(m, kLen);
  }
  return nullptr;
}

// Forks `rounds` times while `loop` runs; each child does what the loop does once, under
// an alarm. Returns how many children were stopped (killed by the alarm) or failed.
static int fork_during(void* (*loop)(void*), int rounds, bool (*in_child)()) {
  g_stop = false;
  pthread_t t;
  pthread_create(&t, nullptr, loop, nullptr);
  usleep(20 * 1000);
  int bad = 0;
  for (int r = 0; r < rounds; ++r) {
    vm::before_fork();
    vm::share_before_fork();
    pid_t child = fork();
    vm::share_after_fork(child == 0);
    vm::after_fork();
    if (child == 0) {
      alarm(2);
      _exit(in_child() ? 0 : 2);
    }
    int status = 0;
    if (child < 0 || waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0)
      ++bad;
    usleep(1000);
  }
  g_stop = true;
  pthread_join(t, nullptr);
  return bad;
}

static bool child_marks() {
  constexpr uint64_t kAt = vm::kGuestLo + (1ull << 34);
  vm::mark(kAt, vm::kPage, true);
  const bool used = !vm::is_free(kAt, vm::kPage);
  vm::mark(kAt, vm::kPage, false);
  return used && vm::is_free(kAt, vm::kPage);
}

static bool child_shares() {
  constexpr size_t kLen = 4 * vm::kPage;
  auto* m = static_cast<uint8_t*>(
      mmap(nullptr, kLen, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  if (m == MAP_FAILED) return false;
  m[0] = 0x11;
  if (!vm::make_shareable(reinterpret_cast<uint64_t>(m), kLen, PROT_READ | PROT_WRITE))
    return false;
  m[1] = 0x22;  // writable again
  return m[0] == 0x11 && m[1] == 0x22;
}

static std::atomic<int> g_holding_change{0};

// Changes a mapping (holds a MapChange) until told to stop.
static void* hold_change(void*) {
  vm::MapChange change;
  g_holding_change = 1;
  while (g_holding_change.load() == 1) usleep(1000);
  return nullptr;
}

struct Move {
  uint64_t at, len;
  int fd;
  bool ok;
};

static void* move(void* arg) {
  auto* m = static_cast<Move*>(arg);
  m->ok = vm::move_shared(m->at, m->len, m->fd, m->len);
  return nullptr;
}

static int entry_file(size_t len) {
  const int fd = static_cast<int>(syscall(SYS_memfd_create, "vmforktest-entry", 1 /*MFD_CLOEXEC*/));
  if (fd >= 0 && ftruncate(fd, static_cast<off_t>(len)) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

// Memory mapped twice (make_shareable, share_at), moved into a file of its own: false if a
// step fails or the mappings are not one memory after it.
static bool share_and_move() {
  constexpr size_t kLen = 4 * vm::kPage;
  auto* m = static_cast<uint8_t*>(
      mmap(nullptr, 2 * kLen, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  if (m == MAP_FAILED) return false;
  const uint64_t at = reinterpret_cast<uint64_t>(m);
  m[0] = 0x31;
  const int fd = entry_file(kLen);
  const bool ok = fd >= 0 && vm::make_shareable(at, kLen, PROT_READ | PROT_WRITE) &&
                  vm::share_at(at, kLen, at + kLen) && vm::move_shared(at + kLen, kLen, fd, kLen);
  if (fd >= 0) close(fd);
  m[1] = 0x32;
  const bool one = ok && m[kLen] == 0x31 && m[kLen + 1] == 0x32;
  munmap(m, 2 * kLen);
  return one;
}

int main() {
  constexpr int kRounds = 40;
  int bad = fork_during(mark_loop, kRounds, child_marks);
  printf("  allocator: %d of %d children stopped or failed\n", bad, kRounds);
  check(bad == 0, "a child forked while another thread holds the allocator's lock allocates");

  bad = fork_during(share_loop, kRounds, child_shares);
  printf("  make_shareable: %d of %d children stopped or failed\n", bad, kRounds);
  check(bad == 0, "a child forked during make_shareable makes memory shareable itself");

  check(child_marks() && child_shares(), "the parent allocates and shares after the forks");

  // Forked while a move waits for a change of mappings under way in another thread: the child
  // has neither thread, and changes mappings and moves memory itself.
  {
    constexpr size_t kLen = 4 * vm::kPage;
    auto* m = static_cast<uint8_t*>(
        mmap(nullptr, 2 * kLen, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    const uint64_t at = reinterpret_cast<uint64_t>(m);
    const int fd = entry_file(kLen);
    const bool set = m != MAP_FAILED && fd >= 0 && vm::make_shareable(at, kLen, PROT_READ | PROT_WRITE) &&
                     vm::share_at(at, kLen, at + kLen);
    check(set, "memory mapped twice, to move");
    if (set) {
      pthread_t changer, mover;
      pthread_create(&changer, nullptr, hold_change, nullptr);
      while (g_holding_change.load() != 1) usleep(1000);
      Move mv{at + kLen, kLen, fd, false};
      pthread_create(&mover, nullptr, move, &mv);
      usleep(50 * 1000);  // the move is waiting for the change by now
      vm::before_fork();
      vm::share_before_fork();
      pid_t child = fork();
      vm::share_after_fork(child == 0);
      vm::after_fork();
      if (child == 0) {
        alarm(2);
        bool ok;
        {
          vm::MapChange change;
          ok = true;
        }
        _exit(ok && share_and_move() ? 0 : 2);
      }
      int status = 0;
      const bool child_ok =
          child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
      g_holding_change = 2;
      pthread_join(changer, nullptr);
      pthread_join(mover, nullptr);
      check(child_ok, "a child forked while a move waits for a change changes and moves memory itself");
      m[0] = 0x41;
      check(mv.ok && m[kLen] == 0x41, "the move goes on in the parent once the change ends");
    }
    if (fd >= 0) close(fd);
    if (m != MAP_FAILED) munmap(m, 2 * kLen);
  }
  if (failures) {
    printf("%d failure(s)\n", failures);
    return 1;
  }
  printf("all passed\n");
  return 0;
}
