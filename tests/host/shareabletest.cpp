// SPDX-License-Identifier: GPL-3.0-or-later

// Host test for vm::make_shareable and vm::share_at on sparse anonymous mappings:
// verifies populated pages preserve their contents and share future writes across aliases,
// untouched pages remain unpopulated sparse holes when /proc/self/pagemap is available, and
// concurrent same-source remaps do not lose populated data after the first thread replaces
// the source VMA with a shared memfd whose PTEs are not yet faulted in. Then vm::move_shared
// (a memory entry of such memory): every mapping of the memfd maps the entry's file after it,
// with its offset and protection, and stays one memory with what another process maps of that
// file; writers, share_at and changes of other mappings at the same time lose nothing and are
// not left on the memfd; a refused step leaves every mapping as it was; a child forked after
// it shares the entry's file.
//   scripts/test-host.sh
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "../../kernel/identity.h"
#include "../../kernel/log.h"
#include "../../kernel/memobj.h"
#include "../../kernel/shm.h"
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

static int g_fails = 0;
static void check(bool ok, const char* what) {
  printf("  %-64s %s\n", what, ok ? "ok" : "FAIL");
  if (!ok) ++g_fails;
}

static bool has_pagemap(void* page_va, size_t hpage) {
  int pm = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
  if (pm < 0) return false;
  uint64_t entry = 0;
  const off_t off = static_cast<off_t>((reinterpret_cast<uintptr_t>(page_va) / hpage) * sizeof(uint64_t));
  const bool ok = pread(pm, &entry, sizeof entry, off) == static_cast<ssize_t>(sizeof entry);
  close(pm);
  return ok;
}

// The name and protection of the host mapping at addr (from /proc/self/maps); false if none
// starts there.
static bool mapping_at(uint64_t addr, char (&name)[256], int* prot) {
  FILE* maps = fopen("/proc/self/maps", "r");
  if (!maps) return false;
  char line[512];
  bool found = false;
  while (!found && fgets(line, sizeof line, maps)) {
    unsigned long lo = 0;
    char perm[8] = "";
    int name_at = 0;
    if (sscanf(line, "%lx-%*x %7s %*x %*s %*u %n", &lo, perm, &name_at) != 2 || lo != addr) continue;
    found = true;
    *prot = (perm[0] == 'r' ? PROT_READ : 0) | (perm[1] == 'w' ? PROT_WRITE : 0);
    snprintf(name, sizeof name, "%s", line + name_at);
    name[strcspn(name, "\n")] = 0;
  }
  fclose(maps);
  return found;
}

// len bytes of private anonymous memory at a guest address (vm::release and vm::protect take
// guest addresses only): its pages are marked used. 0 if there is no room.
static uint64_t guest_map(uint64_t len) {
  for (int tries = 0; tries < 256; ++tries) {
    const uint64_t at = vm::allocate(len, vm::kAllocHint, vm::kPage);
    if (!at) return 0;
    void* p = mmap(reinterpret_cast<void*>(at), len, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (p == reinterpret_cast<void*>(at)) return at;
    if (p != MAP_FAILED) munmap(p, len);  // (its pages stay marked: the next try goes on)
  }
  return 0;
}

static void guest_unmap(uint64_t at, uint64_t len) {
  if (!at) return;
  munmap(reinterpret_cast<void*>(at), len);
  vm::mark(at, len, false);
}

static int entry_file(uint64_t len) {
  const int fd = static_cast<int>(syscall(SYS_memfd_create, "shareabletest-entry", 1 /*MFD_CLOEXEC*/));
  if (fd >= 0 && ftruncate(fd, static_cast<off_t>(len)) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

// A write fault move_shared (or make_shareable) caused waits and is taken again, as ikernel's
// fault handler does; any other ends the test.
static void on_segv(int sig, siginfo_t* si, void*) {
  if (vm::write_held(reinterpret_cast<uint64_t>(si->si_addr))) return;
  signal(sig, SIG_DFL);
}

static std::atomic<bool> g_stop{false};

// Adds 1 to the word at `arg` until g_stop, and returns how many times it did.
static void* count_up(void* arg) {
  auto* w = static_cast<volatile uint64_t*>(arg);
  uint64_t n = 0;
  while (!g_stop.load(std::memory_order_relaxed)) {
    *w = *w + 1;
    ++n;
  }
  return reinterpret_cast<void*>(n);
}

struct Mapper {
  uint64_t src, len;
  uint64_t dst[4];
  pthread_barrier_t* go;
  bool ok;
};

// Maps src again at each dst, as a vm_remap from another thread would.
static void* map_again(void* arg) {
  auto* m = static_cast<Mapper*>(arg);
  pthread_barrier_wait(m->go);
  m->ok = true;
  for (uint64_t d : m->dst) m->ok = vm::share_at(m->src, m->len, d) && m->ok;
  return nullptr;
}

struct Changer {
  uint64_t at, len;
  pthread_barrier_t* go;
  bool ok;
};

// Takes one mapping of the memory away and maps fresh memory there, with a mark in it, as a
// vm_deallocate and a vm_allocate from another thread would.
static void* replace_one(void* arg) {
  auto* c = static_cast<Changer*>(arg);
  pthread_barrier_wait(c->go);
  vm::release(c->at, c->len);
  uint64_t at = c->at;
  c->ok = vm::map_anon(&at, c->len, 0, 0, PROT_READ | PROT_WRITE) == 0 && at == c->at;
  if (c->ok) *reinterpret_cast<volatile uint8_t*>(c->at) = 0xAB;
  return nullptr;
}

static size_t count_resident(void* p, size_t len, size_t hpage) {
  std::vector<unsigned char> vec(len / hpage, 0);
  if (mincore(p, len, vec.data()) != 0) return len / hpage;
  size_t n = 0;
  for (unsigned char v : vec)
    if (v & 1u) ++n;
  return n;
}

int main() {
  printf("shareabletest:\n");
  constexpr uint64_t kLen = 32ull << 20;  // 32 MiB sparse anonymous region
  const long hpage_raw = sysconf(_SC_PAGESIZE);
  const size_t hpage = hpage_raw > 0 ? static_cast<size_t>(hpage_raw) : 4096u;

  void* src_p = mmap(nullptr, kLen, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  void* dst_p = mmap(nullptr, kLen, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  check(src_p != MAP_FAILED && dst_p != MAP_FAILED, "reserve 32 MiB source and destination ranges");
  if (src_p == MAP_FAILED || dst_p == MAP_FAILED) return 1;

#ifdef MADV_NOHUGEPAGE
  (void)madvise(src_p, kLen, MADV_NOHUGEPAGE);
#endif

  const uint64_t src = reinterpret_cast<uint64_t>(src_p);
  const uint64_t dst = reinterpret_cast<uint64_t>(dst_p);

  // Touch only 3 scattered pages out of 32 MiB.
  auto* b_src = static_cast<volatile uint8_t*>(src_p);
  b_src[0] = 0x5A;
  b_src[16 * vm::kPage + 123] = 0xC3;
  b_src[kLen - 7] = 0xE7;

  const bool pm_ok = has_pagemap(src_p, hpage);
  const size_t before_res = count_resident(src_p, kLen, hpage);

  check(vm::make_shareable(src, kLen, PROT_READ | PROT_WRITE), "make_shareable succeeds on 32 MiB sparse mapping");
  check(vm::share_at(src, kLen, dst), "share_at remaps shared memfd to alias");

  if (pm_ok) {
    const size_t after_res = count_resident(src_p, kLen, hpage);
    // Allow generous headroom above initial touched footprint while rejecting full 32 MiB population.
    check(after_res <= before_res + 64 && after_res < (kLen / hpage) / 4,
          "untouched holes stay sparse after make_shareable");
  }

  auto* b_dst = static_cast<volatile uint8_t*>(dst_p);
  check(b_dst[0] == 0x5A && b_dst[16 * vm::kPage + 123] == 0xC3 && b_dst[kLen - 7] == 0xE7 &&
            b_dst[8 * vm::kPage] == 0,
        "populated bytes and untouched zero holes match in alias");

  // Writes to both populated pages and previously untouched sparse holes propagate both ways.
  b_src[16 * vm::kPage + 123] = 0x19;
  b_dst[64 * vm::kPage + 9] = 0x8D;
  check(b_dst[16 * vm::kPage + 123] == 0x19 && b_src[64 * vm::kPage + 9] == 0x8D,
        "writes to populated and sparse pages are shared across both mappings");

  munmap(dst_p, kLen);
  munmap(src_p, kLen);

  struct sigaction sa{};
  sa.sa_sigaction = on_segv;
  sa.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &sa, nullptr);
  alarm(120);  // a move that never ends is a failure, not a test that hangs

  // A memory entry of the second mapping (move_shared): memory mapped three times, the third
  // a part of it, takes the entry's file at every mapping.
  {
    constexpr uint64_t kMoveLen = 16 * vm::kPage;
    const uint64_t src = guest_map(kMoveLen), dst = guest_map(kMoveLen), part = guest_map(4 * vm::kPage);
    check(src && dst && part, "reserve guest ranges for move_shared");
    auto* w = reinterpret_cast<volatile uint8_t*>(src);
    w[0] = 0x11;
    w[3 * vm::kPage + 5] = 0x33;
    w[kMoveLen - 1] = 0x77;
    const bool aliased = vm::make_shareable(src, kMoveLen, PROT_READ | PROT_WRITE) &&
                         vm::share_at(src, kMoveLen, dst) && vm::share_at(src + 2 * vm::kPage, 4 * vm::kPage, part) &&
                         vm::protect(dst, kMoveLen, PROT_READ) == 0;
    check(aliased, "the memory mapped at three places, the second read-only");
    char name[256] = "";
    int prot = 0;
    check(mapping_at(src, name, &prot) && vm::twice_name(name), "make_shareable's file has a name of its own");
    uint64_t off = 1, part_off = 1;
    check(vm::shared_extent(dst, kMoveLen, &off) == kMoveLen && off == 0 &&
              vm::shared_extent(part + vm::kPage, vm::kPage, &part_off) == kMoveLen && part_off == 3 * vm::kPage,
          "shared_extent: the file's size and the range's offset in it");
    check(vm::shared_extent(dst, kMoveLen + vm::kPage, &off) == 0,
          "shared_extent: 0 for a range past the file's mappings");

    const int fd = entry_file(kMoveLen);
    check(fd >= 0 && vm::move_shared(dst, kMoveLen, fd, kMoveLen),
          "move_shared moves the memory into the entry's file");
    void* other = fd >= 0 ? mmap(nullptr, kMoveLen, PROT_READ, MAP_SHARED, fd, 0) : MAP_FAILED;
    struct stat st{};
    const bool sparse =
        fd >= 0 && fstat(fd, &st) == 0 && static_cast<uint64_t>(st.st_blocks) * 512 <= 3 * vm::kPage;
    if (fd >= 0) close(fd);
    check(other != MAP_FAILED, "another mapping of the entry's file (another process's)");
    if (other != MAP_FAILED) {
      auto* o = static_cast<volatile uint8_t*>(other);
      auto* d = reinterpret_cast<volatile uint8_t*>(dst);
      auto* pt = reinterpret_cast<volatile uint8_t*>(part);
      check(o[0] == 0x11 && o[3 * vm::kPage + 5] == 0x33 && o[kMoveLen - 1] == 0x77 && o[8 * vm::kPage] == 0,
            "the entry's file has the memory's bytes");
      check(sparse, "pages of zeros are not written into the entry's file");
      w[0] = 0x12;
      w[3 * vm::kPage + 6] = 0x34;
      check(d[0] == 0x12 && o[0] == 0x12 && pt[vm::kPage + 6] == 0x34 && o[3 * vm::kPage + 6] == 0x34,
            "a later write reaches every mapping and the entry's file");

      // A child forked now maps the entry's file too.
      pid_t child = fork();
      if (child == 0) {
        alarm(5);
        w[9] = 0x99;
        _exit(0);
      }
      int status = 0;
      const bool reaped = child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) &&
                          WEXITSTATUS(status) == 0;
      check(reaped && o[9] == 0x99 && d[9] == 0x99, "a child forked after the move writes into the entry's file");
      munmap(other, kMoveLen);
    }
    int prot_src = -1, prot_dst = -1, prot_part = -1;
    char n_src[256] = "", n_dst[256] = "", n_part[256] = "";
    mapping_at(src, n_src, &prot_src);
    mapping_at(dst, n_dst, &prot_dst);
    mapping_at(part, n_part, &prot_part);
    check(prot_src == (PROT_READ | PROT_WRITE) && prot_dst == PROT_READ && prot_part == (PROT_READ | PROT_WRITE),
          "each mapping keeps its protection");
    check(!vm::twice_name(n_src) && !vm::twice_name(n_dst) && !vm::twice_name(n_part) &&
              vm::shared_extent(src, kMoveLen, &off) == 0,
          "no mapping is left on make_shareable's file");
    guest_unmap(src, kMoveLen);
    guest_unmap(dst, kMoveLen);
    guest_unmap(part, 4 * vm::kPage);
  }

  // A step the host refuses (the entry's file cannot be mapped: open write-only) leaves the
  // memory where it was, every mapping with its protection, and nothing in the file.
  {
    constexpr uint64_t kMoveLen = 4 * vm::kPage;
    const uint64_t src = guest_map(kMoveLen), dst = guest_map(kMoveLen);
    auto* w = reinterpret_cast<volatile uint8_t*>(src);
    auto* d = reinterpret_cast<volatile uint8_t*>(dst);
    bool ok = src && dst;
    if (ok) {
      w[0] = 0x21;
      ok = vm::make_shareable(src, kMoveLen, PROT_READ | PROT_WRITE) && vm::share_at(src, kMoveLen, dst) &&
           vm::protect(dst, kMoveLen, PROT_READ) == 0;
    }
    char path[64];
    const int fd = entry_file(kMoveLen);
    snprintf(path, sizeof path, "/proc/self/fd/%d", fd);
    const int wronly = fd >= 0 ? open(path, O_WRONLY | O_CLOEXEC) : -1;
    check(ok && wronly >= 0 && !vm::move_shared(dst, kMoveLen, wronly, kMoveLen),
          "move_shared refuses a file it cannot map");
    struct stat st{};
    check(fd >= 0 && fstat(fd, &st) == 0 && st.st_blocks == 0, "nothing was written into that file");
    char n_src[256] = "", n_dst[256] = "";
    int prot_src = -1, prot_dst = -1;
    mapping_at(src, n_src, &prot_src);
    mapping_at(dst, n_dst, &prot_dst);
    uint64_t off = 0;
    check(vm::twice_name(n_src) && vm::twice_name(n_dst) && !strcmp(n_src, n_dst) &&
              vm::shared_extent(dst, kMoveLen, &off) == kMoveLen && prot_src == (PROT_READ | PROT_WRITE) &&
              prot_dst == PROT_READ,
          "after a refusal every mapping is as it was");
    if (ok) {
      w[1] = 0x22;
      check(d[0] == 0x21 && d[1] == 0x22, "and the mappings are still one memory");
    }
    if (wronly >= 0) close(wronly);
    if (fd >= 0) close(fd);
    guest_unmap(src, kMoveLen);
    guest_unmap(dst, kMoveLen);
  }

  // At the same time as the move: a thread writing through the first mapping, one mapping the
  // memory again at four more places (share_at), one taking another mapping of it away and
  // putting fresh memory there. No write is lost, every new mapping is on the entry's file, and
  // the fresh memory is left alone.
  {
    constexpr int kRounds = 40;
    constexpr uint64_t kMoveLen = 4 * vm::kPage;
    int lost = 0, left = 0, overwritten = 0, refused = 0;
    for (int round = 0; round < kRounds; ++round) {
      const uint64_t src = guest_map(kMoveLen), ro = guest_map(kMoveLen), gone = guest_map(kMoveLen);
      Mapper mapper{src, kMoveLen, {}, nullptr, false};
      for (uint64_t& d : mapper.dst) d = guest_map(kMoveLen);
      const int fd = entry_file(kMoveLen);
      bool ok = src && ro && gone && fd >= 0;
      for (uint64_t d : mapper.dst) ok = ok && d;
      ok = ok && vm::make_shareable(src, kMoveLen, PROT_READ | PROT_WRITE) && vm::share_at(src, kMoveLen, ro) &&
           vm::share_at(src, kMoveLen, gone) && vm::protect(ro, kMoveLen, PROT_READ) == 0;
      if (!ok) {
        ++refused;
      } else {
        pthread_barrier_t go;
        pthread_barrier_init(&go, nullptr, 3);
        mapper.go = &go;
        Changer changer{gone, kMoveLen, &go, false};
        g_stop = false;
        pthread_t writer, map_thread, change_thread;
        pthread_create(&writer, nullptr, count_up, reinterpret_cast<void*>(src + 64));
        pthread_create(&map_thread, nullptr, map_again, &mapper);
        pthread_create(&change_thread, nullptr, replace_one, &changer);
        pthread_barrier_wait(&go);
        const bool moved = vm::move_shared(ro, kMoveLen, fd, kMoveLen);
        pthread_join(map_thread, nullptr);
        pthread_join(change_thread, nullptr);
        usleep(1000);  // a few more writes after it all
        g_stop = true;
        void* counted = nullptr;
        pthread_join(writer, &counted);
        pthread_barrier_destroy(&go);

        uint64_t file_word = 0;
        const bool read = pread(fd, &file_word, sizeof file_word, 64) == static_cast<ssize_t>(sizeof file_word);
        if (!moved || !mapper.ok || !changer.ok || !read) ++refused;
        if (file_word != reinterpret_cast<uint64_t>(counted) ||
            *reinterpret_cast<volatile uint64_t*>(ro + 64) != reinterpret_cast<uint64_t>(counted))
          ++lost;
        auto* w = reinterpret_cast<volatile uint8_t*>(src);
        w[200] = static_cast<uint8_t>(round + 1);
        uint8_t file_byte = 0;
        (void)!pread(fd, &file_byte, 1, 200);
        uint64_t off = 0;
        const uint8_t mark = static_cast<uint8_t>(round + 1);
        bool all_moved = file_byte == mark && vm::shared_extent(src, kMoveLen, &off) == 0;
        for (uint64_t d : mapper.dst)
          all_moved = all_moved && reinterpret_cast<volatile uint8_t*>(d)[200] == mark &&
                      vm::shared_extent(d, kMoveLen, &off) == 0;
        if (!all_moved) ++left;
        // Fresh memory, not the entry's file: its mark only there, the others' byte not.
        auto* g = reinterpret_cast<volatile uint8_t*>(gone);
        if (g[0] != 0xAB || g[200] != 0 || w[0] == 0xAB) ++overwritten;
      }
      if (fd >= 0) close(fd);
      guest_unmap(src, kMoveLen);
      guest_unmap(ro, kMoveLen);
      guest_unmap(gone, kMoveLen);
      for (uint64_t d : mapper.dst) guest_unmap(d, kMoveLen);
    }
    printf("  move_shared races: %d rounds, %d refused, %d lost writes, %d left behind, %d overwritten\n", kRounds,
           refused, lost, left, overwritten);
    check(refused == 0, "every move and change in the races succeeds");
    check(lost == 0, "no write made during a move is lost");
    check(left == 0, "a mapping made during a move ends on the entry's file");
    check(overwritten == 0, "memory mapped during a move in place of one of its mappings is left alone");
  }
  alarm(0);

  // Concurrent same-source remaps: 4 threads simultaneously call make_shareable + share_at on the
  // same private anonymous range (simulating threads that classified the mapping before taking
  // g_share_lock). Even though the winning make_shareable replaces the source with a freshly
  // mapped shared memfd whose PTEs are not yet faulted in, losing threads must reuse the shared
  // mapping without wiping its contents.
  {
    constexpr int kThreads = 4;
    constexpr int kRounds = 40;
    constexpr uint64_t kRaceLen = 8 * vm::kPage;
    bool race_ok = true;

    for (int round = 0; round < kRounds && race_ok; ++round) {
      void* rsrc_p = mmap(nullptr, kRaceLen, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      void* aliases[kThreads] = {};
      for (int t = 0; t < kThreads; ++t)
        aliases[t] = mmap(nullptr, kRaceLen, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
      if (rsrc_p == MAP_FAILED) {
        race_ok = false;
        break;
      }
      auto* rs = static_cast<volatile uint8_t*>(rsrc_p);
      rs[0] = 0xA1;
      rs[3 * vm::kPage + 17] = 0xB2;
      rs[7 * vm::kPage + 99] = 0xC4;

      struct Arg {
        pthread_barrier_t* bar;
        uint64_t src;
        uint64_t dst;
        uint64_t len;
        std::atomic<int>* bad;
      };
      pthread_barrier_t bar;
      pthread_barrier_init(&bar, nullptr, kThreads);
      std::atomic<int> bad{0};
      pthread_t th[kThreads];
      Arg args[kThreads];
      for (int t = 0; t < kThreads; ++t) {
        args[t] = {&bar, reinterpret_cast<uint64_t>(rsrc_p), reinterpret_cast<uint64_t>(aliases[t]), kRaceLen, &bad};
        pthread_create(
            &th[t], nullptr,
            +[](void* p) -> void* {
              auto* a = static_cast<Arg*>(p);
              pthread_barrier_wait(a->bar);
              if (!vm::make_shareable(a->src, a->len, PROT_READ | PROT_WRITE) ||
                  !vm::share_at(a->src, a->len, a->dst)) {
                a->bad->fetch_add(1);
              }
              return nullptr;
            },
            &args[t]);
      }
      for (int t = 0; t < kThreads; ++t) pthread_join(th[t], nullptr);
      pthread_barrier_destroy(&bar);

      if (bad.load() != 0 || rs[0] != 0xA1 || rs[3 * vm::kPage + 17] != 0xB2 || rs[7 * vm::kPage + 99] != 0xC4)
        race_ok = false;

      // Verify all 4 aliases share the exact same underlying memfd (a write to source reaches all 4).
      rs[5 * vm::kPage + 5] = 0x77;
      for (int t = 0; t < kThreads && race_ok; ++t) {
        auto* ad = static_cast<volatile uint8_t*>(aliases[t]);
        if (ad[0] != 0xA1 || ad[3 * vm::kPage + 17] != 0xB2 || ad[7 * vm::kPage + 99] != 0xC4 ||
            ad[5 * vm::kPage + 5] != 0x77)
          race_ok = false;
      }

      for (int t = 0; t < kThreads; ++t)
        if (aliases[t] != MAP_FAILED) munmap(aliases[t], kRaceLen);
      munmap(rsrc_p, kRaceLen);
    }
    check(race_ok, "concurrent make_shareable preserves bytes and shared backing");
  }

  // vm::map_anon / vm::allocate / vm::protect / vm::deallocate bounds & leak guards.
  {
    uint64_t addr = 0;
    check(vm::map_anon(&addr, vm::kPage, UINT64_MAX, 1 /* VM_FLAGS_ANYWHERE */, PROT_READ | PROT_WRITE) == 3,
          "map_anon with mask=UINT64_MAX returns KERN_NO_SPACE without overflow or SIGFPE");
    check(vm::map_anon(&addr, UINT64_MAX, 0, 1, PROT_READ | PROT_WRITE) == 4,
          "map_anon with size=UINT64_MAX returns KERN_INVALID_ARGUMENT");

    const uint64_t zero_a = vm::allocate(vm::kPage, vm::kAllocHint, 0);
    check(zero_a != 0 && (zero_a & (vm::kPage - 1)) == 0,
          "allocate align=0 safely defaults to kPage alignment");
    if (zero_a) vm::mark(zero_a, vm::kPage, false);

    const uint64_t bad_nonpow2 = vm::allocate(vm::kPage, vm::kAllocHint, vm::kPage * 3);
    check(bad_nonpow2 == 0, "allocate with non-power-of-two align refuses safely");
    if (bad_nonpow2) vm::mark(bad_nonpow2, vm::kPage, false);

    constexpr uint64_t kHugeAlign = 8ull << 30;  // 8 GiB > kGuestLo (4 GiB)
    const uint64_t aligned = vm::allocate(vm::kPage, vm::kAllocHint, kHugeAlign);
    check(aligned != 0 && (aligned & (kHugeAlign - 1)) == 0,
          "allocate aligns absolute guest address rather than offset from kGuestLo");
    if (aligned) vm::mark(aligned, vm::kPage, false);

    const uint64_t hi_hint = vm::allocate(vm::kPage, UINT64_MAX, vm::kPage);
    check(hi_hint != 0, "allocate handles hint=UINT64_MAX without wrap");
    if (hi_hint) vm::mark(hi_hint, vm::kPage, false);

    // Trigger MAP_FAILED deterministically via RLIMIT_AS in a forked child without leaving leaks.
    bool mmap_rollback_ok = false;
    pid_t pid = fork();
    if (pid == 0) {
      bool ok = false;
      rlimit lim{};
      if (getrlimit(RLIMIT_AS, &lim) == 0) {
        rlimit tight{1024 * 1024, lim.rlim_max};
        if (setrlimit(RLIMIT_AS, &tight) == 0) {
          const uint64_t before_bytes = vm::mapped_bytes();
          uint64_t fail_addr = 0;
          const int kr = vm::map_anon(&fail_addr, vm::kPage, 0, 1 /* VM_FLAGS_ANYWHERE */,
                                      PROT_READ | PROT_WRITE);
          ok = (kr == 3) && (vm::mapped_bytes() == before_bytes) &&
               vm::is_free(vm::kAllocHint, vm::kPage);
        }
      }
      _exit(ok ? 0 : 1);
    } else if (pid > 0) {
      int st = 0;
      if (waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0)
        mmap_rollback_ok = true;
    }
    check(mmap_rollback_ok, "map_anon mmap failure rolls back ANYWHERE bitmap pages");

    // Map a single page inside [kAllocHint, kDefaultRangeEnd) to verify protect/deallocate guards.
    uint64_t page = 0;
    for (int step = 0; step < 256; ++step) {
      uint64_t cand = vm::kAllocHint + static_cast<uint64_t>(step) * vm::kPage;
      void* mp = mmap(reinterpret_cast<void*>(cand), vm::kPage, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
      if (mp == reinterpret_cast<void*>(cand)) {
        page = cand;
        break;
      }
      if (mp != MAP_FAILED) munmap(mp, vm::kPage);
    }
    if (page) {
      // A fixed address need only clear the masked bits. A sparse high bit
      // need not imply a power-of-two alignment larger than the guest range.
      uint64_t fixed = page;
      check(vm::map_anon(&fixed, vm::kPage, 1ull << 36, 0, PROT_READ | PROT_WRITE) == 0 && fixed == page,
            "fixed map accepts a sparse high mask independent of allocator alignment");
      check(vm::map_anon(&fixed, vm::kPage, page & -page, 0x4000, PROT_READ | PROT_WRITE) == 1,
            "fixed overwrite rejects an address with a masked bit set");
      check(vm::protect(page + 4, 0, PROT_NONE) == 0,
            "zero-size protect at unaligned address is a no-op");
      auto* p = reinterpret_cast<volatile uint8_t*>(page);
      p[0] = 0x55;
      check(p[0] == 0x55, "zero-size protect leaves existing page protection intact");
      check(vm::protect(page, UINT64_MAX, PROT_READ) == 1,
            "overflowing protect size returns KERN_INVALID_ADDRESS");

      vm::mark(page, vm::kPage, true);
      check(vm::deallocate(page + 4, 0) == 0 && !vm::is_free(page, vm::kPage) && p[0] == 0x55,
            "zero-size deallocate at unaligned address does not unmap page");
      check(vm::deallocate(page, UINT64_MAX) == 0 && !vm::is_free(page, vm::kPage) && p[0] == 0x55,
            "overflowing deallocate size does not unmap page");
      vm::mark(page, vm::kPage, false);
      munmap(reinterpret_cast<void*>(page), vm::kPage);
    } else {
      check(false, "reserve test guest page for zero-size protect/deallocate");
    }

    // Verify XNU heap-tag classification (tags 1 and 11 stay in the default range)
    // and default-range wrap into [kGuestLo, kAllocHint) before spilling above kDefaultRangeEnd.
    check(!vm::is_heap_tag(1) && !vm::is_heap_tag(11) && vm::is_heap_tag(2),
          "VM_MEMORY_MALLOC (1) and VM_MEMORY_MALLOC_NANO (11) stay out of heap range");
    vm::mark(vm::kAllocHint, vm::kDefaultRangeEnd - vm::kAllocHint, true);
    uint64_t wrapped = vm::allocate(vm::kPage, vm::kAllocHint, vm::kPage);
    check(wrapped >= vm::kGuestLo && wrapped < vm::kAllocHint,
          "default-range allocate wraps into [kGuestLo, kAllocHint) before kDefaultRangeEnd+");
    if (wrapped) vm::mark(wrapped, vm::kPage, false);
    vm::mark(vm::kAllocHint, vm::kDefaultRangeEnd - vm::kAllocHint, false);
  }

  printf("shareabletest: %s\n", g_fails ? "FAILED" : "all ok");
  return g_fails ? 1 : 0;
}
