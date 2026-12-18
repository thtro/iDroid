// SPDX-License-Identifier: GPL-3.0-or-later

// Hold a fork/spawn reservation between publishing its guest and host PIDs.
// Include proc.cpp to set up that state without racing a real fork.
#include "../../kernel/proc.cpp"

namespace idroid {
bool guest_signal_is_caught(int) { return false; }
}

namespace p = idroid::proc;
static int calls;
static pid_t target;
static int signo;

// Link with --wrap=kill so even a regression cannot signal the host group.
extern "C" int __wrap_kill(pid_t pid, int sig) {
  ++calls;
  target = pid;
  signo = sig;
  return 0;
}

int main() {
  // Fail safely if this test was built without the linker wrapper.
  if (::kill(getpid(), 0) != 0 || calls != 1) return 1;
  calls = 0;
  static p::Table table{};
  p::g = &table;
  p::self().pid = 1;
  auto& child = table.procs[1];
  child.used = true;
  child.pid = 2;
  child.suspend_count = 1;

  auto send = [&](int sig) {
    idroid::trap::Ctx ctx{};
    uint64_t args[] = {static_cast<uint64_t>(child.pid), static_cast<uint64_t>(sig), 0};
    return p::kill(ctx, args).err;
  };
  constexpr int kContinue = 19;  // Darwin SIGCONT
  int probe = send(0);
  int cont = send(kContinue);
  int killed = send(9);  // Darwin SIGKILL
  if (probe || cont != idroid::darwin::ESRCH_ || killed != idroid::darwin::ESRCH_ ||
      calls || child.suspend_count != 1 || child.suspend_seq.load()) {
    fprintf(stderr, "reservation: probe=%d cont=%d kill=%d calls=%d target=%d suspended=%d\n",
            probe, cont, killed, calls, target, child.suspend_count);
    return 1;
  }

  child.host_pid = getpid();
  if (send(kContinue) || calls != 1 || target != child.host_pid || signo != SIGCONT ||
      child.suspend_count || !child.suspend_seq.load()) {
    fprintf(stderr, "published child did not resume\n");
    return 1;
  }

  // Numbers outside 0..31 are refused with EINVAL, before the pid is looked at, and nothing
  // reaches the host: a real-time number and the kernel's own suspend number included.
  calls = 0;
  const int einval = idroid::darwin::EINVAL_;
  for (int bad : {32, 33, 63, 64, 99, -1, -32, 0x7fffffff}) {
    if (send(bad) != einval) {
      fprintf(stderr, "signal %d to a live process: not EINVAL\n", bad);
      return 1;
    }
    idroid::trap::Ctx ctx{};
    uint64_t gone[] = {static_cast<uint64_t>(99999), static_cast<uint64_t>(static_cast<int64_t>(bad)), 0};
    if (p::kill(ctx, gone).err != einval) {
      fprintf(stderr, "signal %d to a missing pid: not EINVAL\n", bad);
      return 1;
    }
    // Group forms too.
    uint64_t group[] = {static_cast<uint64_t>(static_cast<int64_t>(-1)),
                        static_cast<uint64_t>(static_cast<int64_t>(bad)), 0};
    uint64_t own[] = {0, static_cast<uint64_t>(static_cast<int64_t>(bad)), 0};
    if (p::kill(ctx, group).err != einval || p::kill(ctx, own).err != einval) {
      fprintf(stderr, "signal %d to a group: not EINVAL\n", bad);
      return 1;
    }
  }
  if (calls) {
    fprintf(stderr, "a refused signal reached the host (%d calls)\n", calls);
    return 1;
  }
  // Number 0 only probes, and the last valid number is accepted; a missing pid is still ESRCH.
  idroid::trap::Ctx ctx{};
  uint64_t gone0[] = {99999, 0, 0};
  uint64_t gone31[] = {99999, 31, 0};
  if (send(0) || p::kill(ctx, gone0).err != idroid::darwin::ESRCH_ ||
      p::kill(ctx, gone31).err != idroid::darwin::ESRCH_) {
    fprintf(stderr, "valid numbers regressed\n");
    return 1;
  }
  puts("ok reserved and published child signals");

  // A kevent watcher reads its EVFILT_PROC targets in one batch (one lock hold per process
  // event, not one a knote): the batch must agree with event_state for each pid, including
  // an exited child and a pid that is gone (its status then from the knote's exit watch),
  // and leave the lock free.
  child.execs = 3;
  child.forks = 5;
  auto& dead = table.procs[2];
  dead.used = true;
  dead.pid = 7;
  dead.exited = true;
  dead.status = 0x0100;
  dead.forks = 1;
  p::ExitWatch gone_watch{nullptr, 1, 99, 0x0900};
  const int32_t pids[] = {2, 99, 7, 1, 2};
  p::EventState st[5];
  for (int i = 0; i < 5; ++i) st[i] = {pids[i], &gone_watch, 0xdead, 0xdead, -1, true, true};
  p::event_states(st, 5);
  for (int i = 0; i < 5; ++i) {
    uint32_t execs = 0, forks = 0;
    bool exited = false;
    int32_t status = -1;
    p::ExitWatch* w = &gone_watch;
    bool found = p::event_state(pids[i], &execs, &forks, &exited, &status, &w);
    if (st[i].found != found || st[i].status != status || st[i].watch != w ||
        (found && (st[i].execs != execs || st[i].forks != forks || st[i].exited != exited))) {
      fprintf(stderr, "event_states[%d] pid %d disagrees with event_state\n", i, pids[i]);
      return 1;
    }
  }
  if (st[1].found || st[1].status != 0x0900 || !st[2].exited || st[2].status != 0x0100 ||
      st[0].execs != 3 || st[4].forks != 5 || table.lock.s_.load()) {
    fprintf(stderr, "event_states batch wrong or lock held\n");
    return 1;
  }
  p::event_states(nullptr, 0);  // no EVFILT_PROC knotes: nothing read

  // EVFILT_SIGNAL: every count of a process in one read, matching signal_posts.
  dead.sig_posted[9] = 4;
  dead.sig_posted[31] = 2;
  uint32_t posts[32];
  for (auto& n : posts) n = 0xdead;
  p::signal_posts_all(7, posts);
  for (int s = 0; s < 32; ++s)
    if (posts[s] != (s ? p::signal_posts(7, s) : 0u)) {
      fprintf(stderr, "signal_posts_all[%d] = %u\n", s, posts[s]);
      return 1;
    }
  p::signal_posts_all(99, posts);
  for (uint32_t n : posts)
    if (n || table.lock.s_.load()) {
      fprintf(stderr, "signal_posts_all of a gone pid not zero\n");
      return 1;
    }
  puts("ok batched process event reads");
  return 0;
}
